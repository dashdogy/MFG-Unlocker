#include "common.h"
#include "diagnostic_paths.h"
#include "status_transport.h"
#include "ui_status_json.h"
#include "temporal_interval_trace.h"
#include "runtime_log_setting.h"
#include <aclapi.h>
#include <cstdlib>
#include <fstream>
#include <string>
#pragma comment(lib, "advapi32.lib")
using namespace harness;
// GitHub issue 122: the candidate rewrites its status file every 30 s; this test polls it, so it asks for every second.
[[maybe_unused]] static const bool kStatusFileEverySecond = SetEnvironmentVariableW(L"RTXMFG_DIAGNOSTIC_STATUS_HEARTBEAT", L"1") != FALSE;
// Only the standalone trace-file test uses this stub. It submits no NGX work;
// the candidate DLL retains its unchanged authoritative GPU selection policy.
namespace gpu_dispatch { bool UsesTranslatedProgram() noexcept {return false;} }
static std::string ReadText(const std::filesystem::path& path) {
    std::ifstream file(path);return {std::istreambuf_iterator<char>(file),{}};
}
static bool Has(const std::string& text,const char* key,uint64_t value) {
    const auto token=std::string("\"")+key+"\":"+std::to_string(value);
    const auto at=text.find(token);
    return at!=std::string::npos && at+token.size()<text.size()
        && (text[at+token.size()]==','||text[at+token.size()]=='}');
}
static bool ReadFileText(const std::wstring& path,std::string& result){result=ReadText(path);return !result.empty();}
// V1.8: in MFG-Unlocker beside this executable (mod_folder.h), as the candidate in this process computes it.
static std::filesystem::path StatusPath(){return std::filesystem::path(mod_folder::Directory())/L"RTXMFG-Universal.status.json";}
// Denies (or gives back) the current user's right to create files and folders
// in one folder, like a protected game install. Restore puts the old DACL back.
struct CreateDenied {
    std::wstring path;PSECURITY_DESCRIPTOR original=nullptr;PACL originalDacl=nullptr;
    bool Deny(const std::filesystem::path& directory) {
        path=directory.wstring();
        if(GetNamedSecurityInfoW(path.c_str(),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,nullptr,nullptr,&originalDacl,nullptr,&original)!=ERROR_SUCCESS)return false;
        HANDLE token=nullptr;
        if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return false;
        alignas(TOKEN_USER) BYTE buffer[512]{};DWORD bytes=0;
        const bool user=GetTokenInformation(token,TokenUser,buffer,sizeof(buffer),&bytes)!=FALSE;
        CloseHandle(token);
        if(!user)return false;
        EXPLICIT_ACCESSW deny{};
        deny.grfAccessPermissions=FILE_ADD_FILE|FILE_ADD_SUBDIRECTORY;deny.grfAccessMode=DENY_ACCESS;deny.grfInheritance=NO_INHERITANCE;
        deny.Trustee.TrusteeForm=TRUSTEE_IS_SID;deny.Trustee.TrusteeType=TRUSTEE_IS_USER;
        deny.Trustee.ptstrName=static_cast<LPWSTR>(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid);
        PACL dacl=nullptr;
        if(SetEntriesInAclW(1,&deny,originalDacl,&dacl)!=ERROR_SUCCESS)return false;
        const DWORD set=SetNamedSecurityInfoW(path.data(),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,nullptr,nullptr,dacl,nullptr);
        LocalFree(dacl);return set==ERROR_SUCCESS;
    }
    bool Restore() {
        if(!original)return true;
        const DWORD set=SetNamedSecurityInfoW(path.data(),SE_FILE_OBJECT,DACL_SECURITY_INFORMATION,nullptr,nullptr,originalDacl,nullptr);
        LocalFree(original);original=nullptr;return set==ERROR_SUCCESS;
    }
    ~CreateDenied(){Restore();}
};
static int Worker(const wchar_t* mode,const wchar_t* dll,const wchar_t* events) {
    if(!wcscmp(mode,L"worker-log")) {
        // Runs from a folder it cannot write: the candidate's log must land in %TEMP%.
        if(!Check(LoadCandidate(dll)!=nullptr,"log worker loads exact candidate"))return 1;
        const auto log=std::filesystem::path(diagnostic_paths::TempDirectory())/diagnostic_paths::FileName(diagnostic_paths::Executable());
        for(unsigned i=0;i<480&&ReadText(log).find("Patch worker started")==std::string::npos;++i)Sleep(25);
        Check(ReadText(log).find("Patch worker started")!=std::string::npos,"candidate writes its runtime log to %TEMP% when the game folder cannot be written");
        return gFailures?1:0;
    }
    if(!wcscmp(mode,L"worker-trace")||!wcscmp(mode,L"worker-notrace")) {
        // GitHub issue 122: the CSV is an opt-in diagnostic; the counters (the FPS readout) run either way.
        const bool file=!wcscmp(mode,L"worker-trace");
        SetEnvironmentVariableW(L"RTXMFG_DIAGNOSTIC_INTERVAL_TRACE",file?L"1":nullptr);
        const auto directory=std::filesystem::path(diagnostic_paths::RuntimeLog()).parent_path();
        temporal_interval_trace::Initialize(directory.c_str(),diagnostic_paths::Executable().c_str());
        temporal_interval_trace::SetEnabled(true);
        temporal_interval_trace::Record(nullptr,nullptr,false);
        temporal_interval_trace::Flush();
        const auto snapshot=temporal_interval_trace::ReadSnapshot();
        Check(temporal_interval_trace::FileEnabled()==file,file?"trace file opted in":"trace file off by default");
        Check(snapshot.invalidSamples==1&&!snapshot.droppedSamples,"trace counters record the sample with or without the file");
        Check(snapshot.logReady==file,file?"production trace writer opens stable file":"trace writer opens no file by default");
        return gFailures?1:0;
    }
    if(!wcscmp(mode,L"worker-cadence")) {
        // GitHub issue 122, production cadence: the in-process copy advances every second; the 1 s heartbeat leaves
        // the file alone (it is rewritten at startup, on state changes and every 30 s).
        SetEnvironmentVariableW(L"RTXMFG_DIAGNOSTIC_STATUS_HEARTBEAT",nullptr);
        if(!Check(LoadCandidate(dll)!=nullptr,"cadence worker loads exact candidate"))return 1;
        auto valid=[](const std::string& s){return ui_status_json::CompleteObject(s)
            &&Has(s,"pid",GetCurrentProcessId())&&Has(s,"processBirth",diagnostic_paths::ProcessBirth());};
        auto heartbeat=[](const std::string& s)->uint64_t{
            const std::string key="\"heartbeat\":";const auto at=s.find(key);
            return at==std::string::npos?0:std::strtoull(s.c_str()+at+key.size(),nullptr,10);};
        std::string current;
        for(unsigned i=0;i<320&&status_transport::Read(StatusPath().wstring(),current,&ReadFileText,valid)==status_transport::Source::None;++i)Sleep(25);
        Sleep(3000);
        std::error_code error;
        const auto written=std::filesystem::last_write_time(StatusPath(),error);
        if(!Check(!error&&valid(ReadText(StatusPath())),"startup writes this launch's status file"))return 1;
        Check(status_transport::Read(StatusPath().wstring(),current,&ReadFileText,valid)==status_transport::Source::Fallback,
            "status reader takes the in-process copy");
        const uint64_t first=heartbeat(current);
        Sleep(10000);
        Check(status_transport::Read(StatusPath().wstring(),current,&ReadFileText,valid)==status_transport::Source::Fallback
            &&first&&heartbeat(current)>=first+8,"in-process status advances every second");
        const auto later=std::filesystem::last_write_time(StatusPath(),error);
        Check(!error&&later==written,"the 1 s heartbeat does not rewrite the status file");
        return gFailures?1:0;
    }
    if(!Check(LoadCandidate(dll)!=nullptr,"retention worker loads exact candidate"))return 1;
    std::string current;
    auto valid=[](const std::string& s){return ui_status_json::CompleteObject(s)
        &&Has(s,"pid",GetCurrentProcessId())&&Has(s,"processBirth",diagnostic_paths::ProcessBirth());};
    status_transport::Source source=status_transport::Source::None;
    for(unsigned i=0;i<320;++i) {
        source=status_transport::Read(StatusPath().wstring(),current,&ReadFileText,valid);
        if(source!=status_transport::Source::None)break;
        Sleep(25);
    }
    if(!Check(source!=status_transport::Source::None&&valid(current),"worker receives only its own current-lifetime snapshot"))return 1;
    if(!wcscmp(mode,L"worker-rival"))Check(source==status_transport::Source::Fallback,"overlapping launch uses process memory without stealing primary file");
    // Past the startup log lines and at least one 1 s status file heartbeat.
    if(!wcscmp(mode,L"worker-settle"))Sleep(2500);
    if(!wcscmp(mode,L"worker-hold")) {
        HANDLE ready=OpenEventW(EVENT_MODIFY_STATE,FALSE,(std::wstring(events)+L"-Ready").c_str());
        HANDLE release=OpenEventW(SYNCHRONIZE,FALSE,(std::wstring(events)+L"-Release").c_str());
        if(!ready||!release)return 1;
        SetEvent(ready);
        Check(WaitForSingleObject(release,30000)==WAIT_OBJECT_0,"owner released by test coordinator");
        CloseHandle(ready);CloseHandle(release);
    }
    return gFailures?1:0;
}
struct Child {
    PROCESS_INFORMATION process{};
    bool Start(const wchar_t* mode,const wchar_t* dll,const std::wstring& events,const std::wstring& executable=diagnostic_paths::Executable()) {
        auto command=L"\""+executable+L"\" "+mode+L" \""+dll+L"\" \""+events+L"\"";
        STARTUPINFOW startup{};startup.cb=sizeof(startup);
        startup.dwFlags=STARTF_USESTDHANDLES;
        startup.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE);startup.hStdError=GetStdHandle(STD_ERROR_HANDLE);startup.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
        return CreateProcessW(nullptr,command.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,nullptr,&startup,&process)!=FALSE;
    }
    bool Finish(DWORD milliseconds=12000) {
        if(!process.hProcess||WaitForSingleObject(process.hProcess,milliseconds)!=WAIT_OBJECT_0)return false;
        DWORD code=1;GetExitCodeProcess(process.hProcess,&code);return code==0;
    }
    ~Child(){if(process.hProcess){if(WaitForSingleObject(process.hProcess,0)==WAIT_TIMEOUT)TerminateProcess(process.hProcess,2);CloseHandle(process.hProcess);}if(process.hThread)CloseHandle(process.hThread);}
};
int wmain(int argc,wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
    if(argc==4)return Worker(argv[1],argv[2],argv[3]);
    if(argc!=3)return 2;
    const auto log=diagnostic_paths::RuntimeLog();
    const auto csv=std::filesystem::path(log).parent_path()/diagnostic_paths::FileName(diagnostic_paths::Executable(),L"-intervals.csv");
    if(!wcscmp(argv[1],L"log-rotation")){
        const auto stem=log.substr(0,log.size()-4);
        const auto previous=stem+L".previous.log",older=stem+L".previous2.log";
        for(const auto& held:{log,previous,older}){
            std::ofstream(std::filesystem::path(log))<<"CRASH-MARKER";
            std::ofstream(std::filesystem::path(previous))<<"PREVIOUS-MARKER";
            std::ofstream(std::filesystem::path(older))<<"OLDER-MARKER";
            // An editor that allows writes but denies rename can still lose the open file to truncation.
            HANDLE reader=CreateFileW(held.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,
                nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            if(!Check(reader!=INVALID_HANDLE_VALUE,"hold a rotation slot without delete sharing"))return 1;
            Child next;
            Check(next.Start(L"worker",argv[2],L"unused")&&next.Finish(),"launch with blocked rotation");
            CloseHandle(reader);
            Check(ReadText(log)=="CRASH-MARKER","the unrotated crash log survives");
            Check(ReadText(held==log?older:previous)=="PREVIOUS-MARKER","the previous session survives");
            const auto pid=next.process.dwProcessId;
            const auto marker="Patch worker started for PID "+std::to_string(pid);
            Check(ReadText(stem+L".busy.log").find(marker)!=std::string::npos
                ||ReadText(stem+L"."+std::to_wstring(pid)+L".log").find(marker)!=std::string::npos,
                "the new session uses an alternate log");
        }
        Child recovered;
        Check(recovered.Start(L"worker",argv[2],L"unused")&&recovered.Finish(),"launch after the editor closes");
        Check(ReadText(previous)=="CRASH-MARKER"&&ReadText(log).find("Patch worker started")!=std::string::npos,
            "normal rotation resumes after the lock clears");
        return gFailures?1:0;
    }
    if(!wcscmp(argv[1],L"interval-retention")) {
        std::ofstream(csv)<<"PREVIOUS-TRACE-MARKER";
        Child first;Check(first.Start(L"worker-trace",argv[2],L"unused")&&first.Finish(),"first trace process exits cleanly");
        Check(ReadText(csv).find("PREVIOUS-TRACE-MARKER")==std::string::npos,"first trace launch truncates previous file");
        std::ofstream(csv,std::ios::app)<<"RESTART-TRACE-MARKER";
        Child next;Check(next.Start(L"worker-trace",argv[2],L"unused")&&next.Finish(),"second trace process exits cleanly");
        Check(ReadText(csv).find("RESTART-TRACE-MARKER")==std::string::npos,"next trace launch overwrites same file");
        Check(ReadText(csv).starts_with("# NGX temporal-request trace."),"trace file retains production header");
        Check(ReadText(csv).find("\n1,")!=std::string::npos,"opted-in trace file holds the recorded sample");
        std::filesystem::remove(csv);
        Child quiet;Check(quiet.Start(L"worker-notrace",argv[2],L"unused")&&quiet.Finish(),"untraced process exits cleanly");
        Check(!std::filesystem::exists(csv),"no trace file without RTXMFG_DIAGNOSTIC_INTERVAL_TRACE=1");
        return gFailures?1:0;
    }
    if(!wcscmp(argv[1],L"status-cadence")) {
        Child child;
        Check(child.Start(L"worker-cadence",argv[2],L"unused")&&child.Finish(25000),"cadence worker exits cleanly");
        return gFailures?1:0;
    }
    if(!wcscmp(argv[1],L"log-toggle")) {
        // GitHub issue 122: Diagnostics > Write log file in the menu, [Diagnostics] Logging in RTX40MFG-UI.ini in
        // MFG-Unlocker beside the game. On by default; only an explicit off stops the log, from the next launch.
        const auto ini=runtime_log_setting::Path();
        const auto previous=std::filesystem::path(log).replace_extension(L".previous.log");
        std::error_code ignored;
        std::filesystem::remove(ini,ignored);
        Check(!ini.empty()&&std::filesystem::path(ini).parent_path()==std::filesystem::path(log).parent_path(),"log setting is saved beside the log, in MFG-Unlocker");
        Check(runtime_log_setting::SavedOn(),"log is on without a settings file");
        Check(runtime_log_setting::Save(false)&&!runtime_log_setting::SavedOn(),"menu saves the log off");
        std::filesystem::remove(previous);
        std::ofstream(std::filesystem::path(log))<<"LOG-OFF-MARKER";
        Child off;
        Check(off.Start(L"worker-settle",argv[2],L"unused")&&off.Finish(),"launch with the log off exits cleanly");
        Check(ReadText(log)=="LOG-OFF-MARKER","log off: the launch leaves the old log untouched");
        Check(!std::filesystem::exists(previous),"log off: the launch rotates nothing");
        Check(Has(ReadText(StatusPath()),"pid",off.process.dwProcessId),"log off: the status file is still written");
        WritePrivateProfileStringW(runtime_log_setting::kSection,runtime_log_setting::kKey,L"maybe",ini.c_str());
        Check(runtime_log_setting::SavedOn(),"an unknown saved value keeps the log on");
        Child odd;
        Check(odd.Start(L"worker-settle",argv[2],L"unused")&&odd.Finish(),"launch with an unknown saved value exits cleanly");
        Check(ReadText(previous)=="LOG-OFF-MARKER","log on again: the old log rotates to .previous.log");
        Check(ReadText(log).find("Diagnostic files: runtime log on (saved value is not 1 or 0)")!=std::string::npos,
            "unknown saved value: the launch logs and says the value was not 1 or 0");
        Check(runtime_log_setting::Save(true)&&runtime_log_setting::SavedOn(),"menu saves the log on");
        Child on;
        Check(on.Start(L"worker-settle",argv[2],L"unused")&&on.Finish(),"launch with the log on exits cleanly");
        Check(ReadText(log).find("Diagnostic files: runtime log on ([Diagnostics] Logging=0")!=std::string::npos,
            "log on: the launch writes its log");
        std::filesystem::remove(ini,ignored);
        return gFailures?1:0;
    }
    if(!wcscmp(argv[1],L"earlier-layout")) {
        // V1.8: the first launch takes in what an earlier version left beside the executable. Settings keys merge into
        // MFG-Unlocker's copy (the earlier file's keys win), the control file, window layout, logs and dumps move in,
        // and files that are not the mod's stay where they are. The candidate does it at load, before its worker reads
        // a setting or rotates the log.
        const auto executable=std::filesystem::path(diagnostic_paths::Executable());
        const auto game=std::filesystem::current_path()/L"earlier-game";
        const auto folder=game/L"MFG-Unlocker";
        std::error_code ignored;
        std::filesystem::remove_all(game,ignored);
        std::filesystem::create_directories(folder);
        const auto copy=game/executable.filename();
        std::filesystem::copy_file(executable,copy,std::filesystem::copy_options::overwrite_existing);
        const auto earlierIni=game/L"RTX40MFG-UI.ini";
        const auto folderIni=folder/L"RTX40MFG-UI.ini";
        WritePrivateProfileStringW(L"EarlierLayout",L"Kept",L"folder",folderIni.c_str());
        WritePrivateProfileStringW(L"EarlierLayout",L"Replaced",L"folder",folderIni.c_str());
        WritePrivateProfileStringW(L"EarlierLayout",L"Replaced",L"earlier",earlierIni.c_str());
        WritePrivateProfileStringW(L"EarlierLayout",L"Added",L"earlier",earlierIni.c_str());
        const std::wstring name=diagnostic_paths::FileName(copy.wstring());
        std::ofstream(game/name)<<"EARLIER-LAYOUT-LOG";
        std::ofstream(game/L"RTXMFG-Universal.json")<<"{\"followGame\":true,\"mode\":\"follow\",\"multiplier\":2,"
            "\"dynamicTargetFrameRate\":0,\"dlssgPreset\":0,\"vsyncMode\":0,\"reflexFrameLimitFps\":0,"
            "\"generatedOnlyDebug\":false,\"intervalLogging\":false,\"version\":13}\n";
        std::ofstream(game/L"RTX40MFG-UI-layout.ini")<<"[Window][Earlier]\nPos=1,1\n";
        std::ofstream(game/L"RTXMFG-earlier.crash.dmp")<<"EARLIER-DUMP";
        std::ofstream(game/L"RTXMFG-notes.md")<<"NOT-THE-MODS";
        std::filesystem::create_directories(game/L"RTXMFG-Streamline");
        std::ofstream(game/L"RTXMFG-Streamline"/L"sl.interposer.dll")<<"NOT-THE-MODS";
        const auto value=[&](const wchar_t* key) {
            wchar_t text[32]{};
            GetPrivateProfileStringW(L"EarlierLayout",key,L"",text,32,folderIni.c_str());
            return std::wstring(text);
        };
        Child first;
        Check(first.Start(L"worker-settle",argv[2],L"unused",copy.wstring())&&first.Finish(),"launch over an earlier layout exits cleanly");
        Check(!std::filesystem::exists(earlierIni)&&value(L"Kept")==L"folder"&&value(L"Replaced")==L"earlier"&&value(L"Added")==L"earlier",
            "settings: the earlier file's keys merge into MFG-Unlocker's copy, which keeps its others, and the earlier file is gone");
        Check(!std::filesystem::exists(game/L"RTXMFG-Universal.json")&&std::filesystem::exists(folder/L"RTXMFG-Universal.json")
            &&!std::filesystem::exists(game/L"RTX40MFG-UI-layout.ini")&&std::filesystem::exists(folder/L"RTX40MFG-UI-layout.ini")
            &&!std::filesystem::exists(game/L"RTXMFG-earlier.crash.dmp")&&ReadText(folder/L"RTXMFG-earlier.crash.dmp")=="EARLIER-DUMP",
            "the control file, window layout and dumps move into MFG-Unlocker");
        Check(ReadText(std::filesystem::path(folder/name).replace_extension(L".previous.log"))=="EARLIER-LAYOUT-LOG",
            "the earlier log moves in and rotates to .previous.log");
        Check(ReadText(folder/name).find("earlier files beside the game 5 taken in, 0 left there")!=std::string::npos,
            "the candidate takes the earlier layout in at load and logs it");
        Check(!std::filesystem::exists(game/name)&&!std::filesystem::exists(game/L"RTXMFG-Universal.status.json")
            &&std::filesystem::exists(folder/L"RTXMFG-Universal.status.json"),"the log and status file are written in MFG-Unlocker only");
        Check(ReadText(game/L"RTXMFG-notes.md")=="NOT-THE-MODS"&&std::filesystem::exists(game/L"RTXMFG-Streamline"/L"sl.interposer.dll"),
            "files and folders that are not the mod's stay beside the executable");
        // A key put beside the executable later (an old guide, a tool) is taken in at the next launch.
        WritePrivateProfileStringW(L"EarlierLayout",L"Later",L"earlier",earlierIni.c_str());
        Child next;
        Check(next.Start(L"worker-settle",argv[2],L"unused",copy.wstring())&&next.Finish(),"next launch exits cleanly");
        Check(!std::filesystem::exists(earlierIni)&&value(L"Later")==L"earlier"&&value(L"Kept")==L"folder"&&value(L"Replaced")==L"earlier",
            "a key added beside the executable later merges in without dropping the folder's settings");
        Check(ReadText(folder/name).find("earlier files beside the game 1 taken in, 0 left there")!=std::string::npos,
            "the next launch takes in only the new file");
        return gFailures?1:0;
    }
    if(!wcscmp(argv[1],L"log-location")) {
        const auto executable=std::filesystem::path(diagnostic_paths::Executable());
        Check(std::filesystem::path(log).parent_path()==executable.parent_path()/L"MFG-Unlocker","runtime log is in MFG-Unlocker beside the executable");
        const auto game=std::filesystem::current_path()/L"protected-game";
        const auto temp=std::filesystem::current_path()/L"fallback-temp";
        std::filesystem::create_directories(game);std::filesystem::create_directories(temp);
        const auto copy=game/executable.filename();
        std::filesystem::copy_file(executable,copy,std::filesystem::copy_options::overwrite_existing);
        auto entries=[&]{size_t n=0;for(const auto& e:std::filesystem::directory_iterator(game)){(void)e;++n;}return n;};
        Check(diagnostic_paths::CanCreateFiles(game.wstring())&&entries()==1,"write probe passes in a writable folder and leaves nothing behind");
        CreateDenied denied;
        if(!Check(denied.Deny(game),"game folder denies file creation"))return 1;
        Check(!diagnostic_paths::CanCreateFiles(game.wstring()),"write probe fails in a folder that denies file creation");
        // The child inherits TEMP/TMP; put them back for this process afterwards.
        wchar_t savedTemp[MAX_PATH]{},savedTmp[MAX_PATH]{};
        GetEnvironmentVariableW(L"TEMP",savedTemp,MAX_PATH);GetEnvironmentVariableW(L"TMP",savedTmp,MAX_PATH);
        SetEnvironmentVariableW(L"TEMP",temp.c_str());SetEnvironmentVariableW(L"TMP",temp.c_str());
        Child child;
        const bool started=child.Start(L"worker-log",argv[2],L"unused",copy.wstring());
        SetEnvironmentVariableW(L"TEMP",savedTemp[0]?savedTemp:nullptr);SetEnvironmentVariableW(L"TMP",savedTmp[0]?savedTmp:nullptr);
        Check(started&&child.Finish(),"launch from a protected game folder exits cleanly");
        const auto name=diagnostic_paths::FileName(copy.wstring());
        Check(ReadText(temp/name).find("Patch worker started")!=std::string::npos,"protected game folder: runtime log falls back to %TEMP%");
        Check(!std::filesystem::exists(game/name)&&entries()==1,"nothing is written in the protected game folder");
        Check(denied.Restore(),"game folder permissions restored");
        return gFailures?1:0;
    }
    Check(std::filesystem::path(log).parent_path()==std::filesystem::path(diagnostic_paths::Executable()).parent_path()/L"MFG-Unlocker",
        "runtime log is in MFG-Unlocker beside the executable");
    Check(diagnostic_paths::FileName(L"C:\\one\\game.exe")!=diagnostic_paths::FileName(L"D:\\two\\game.exe"),"same executable names in different games have different logs");
    Check(diagnostic_paths::PathHash(L"C:\\GAME\\game.exe")==diagnostic_paths::PathHash(L"c:/game/game.exe"),"path identity is insensitive to ASCII case and slash spelling");
    std::ofstream(std::filesystem::path(log))<<"PREVIOUS-LAUNCH-MARKER";
    std::ofstream(StatusPath())<<"{\"previous-launch\":true}";
    const auto events=L"Local\\RTXMFG-RetentionTest-"+std::to_wstring(GetCurrentProcessId());
    HANDLE ready=CreateEventW(nullptr,TRUE,FALSE,(events+L"-Ready").c_str());
    HANDLE release=CreateEventW(nullptr,TRUE,FALSE,(events+L"-Release").c_str());
    Child owner;
    if(!Check(owner.Start(L"worker-hold",argv[2],events),"first launch starts"))return 1;
    if(!Check(WaitForSingleObject(ready,12000)==WAIT_OBJECT_0,"first launch publishes stable status"))return 1;
    Check(Has(ReadText(StatusPath()),"pid",owner.process.dwProcessId),"stable status belongs to first live launch");
    Child rival;
    Check(rival.Start(L"worker-rival",argv[2],events)&&rival.Finish(),"overlapping launch remains isolated and exits cleanly");
    Check(Has(ReadText(StatusPath()),"pid",owner.process.dwProcessId),"overlapping launch preserves owner's primary snapshot");
    SetEvent(release);Check(owner.Finish(),"first launch exits cleanly");
    CloseHandle(ready);CloseHandle(release);
    Check(ReadText(log).find("PREVIOUS-LAUNCH-MARKER")==std::string::npos,"first launch truncates previous runtime log");
    std::ofstream(std::filesystem::path(log),std::ios::app)<<"RESTART-MARKER";
    Child next;
    Check(next.Start(L"worker",argv[2],events)&&next.Finish(),"next launch reacquires abandoned status ownership");
    Check(Has(ReadText(StatusPath()),"pid",next.process.dwProcessId),"same snapshot path now belongs to next launch");
    Check(ReadText(log).find("RESTART-MARKER")==std::string::npos,"next launch overwrites same runtime log");
    size_t snapshots=0;
    for(const auto& entry:std::filesystem::directory_iterator(StatusPath().parent_path()))
        if(entry.path().filename().wstring().ends_with(L".status.json"))++snapshots;
    Check(snapshots==1,"three launches leave exactly one disk status snapshot");
    Check(std::filesystem::exists(log),"stable runtime log is present");
    return gFailures?1:0;
}
