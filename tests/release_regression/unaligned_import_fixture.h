#pragma once
#include <Windows.h>
#include <array>
#include <cstring>

// Test-only relocation of import descriptors to unaligned copies in this
// executable's mapped .data section. Normal callsites retain their original
// IATs, so the candidate must catch real public-entry calls rather than merely
// overwriting the synthetic slots. No game file is used or changed.
// The aligned variant relocates only USER32 to an eight-byte-aligned copy,
// as in the Microsoft Store MSFS 2024 executable whose aligned input imports
// sit in a page that turns executable after startup.
namespace unaligned_fixture {
alignas(16) inline std::array<std::array<unsigned char,32768>,3> storage{};
inline std::array<size_t,3> sizes{};
inline std::array<std::array<unsigned char,32768>,3> baseline{};
inline DWORD inputProtection = 0;
inline DWORD graphicsProtection = 0;
inline size_t tables = 2;
inline size_t offset = 4;
inline bool inputOnly = false;
inline bool MakeInputPagesExecutable() {
    DWORD previous=0;
    if(!sizes[1]||!VirtualProtect(storage[1].data()+offset,sizes[1],PAGE_EXECUTE_READWRITE,&previous))return false;
    inputProtection=PAGE_EXECUTE_READWRITE;
    return true;
}
inline bool MakeGraphicsPagesExecutable() {
    DWORD previous=0;
    if(!sizes[2]||!VirtualProtect(storage[2].data()+offset,sizes[2],PAGE_EXECUTE_READWRITE,&previous))return false;
    graphicsProtection=PAGE_EXECUTE_READWRITE;
    return true;
}
inline bool Prepare(bool graphics=false,bool alignedInput=false) {
    tables=graphics?3:2;
    offset=alignedInput?8:4;
    inputOnly=alignedInput;
    auto* base=reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos=reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    const auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
    auto* imports=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    unsigned found=0;
    for(auto* imp=imports;imp->Name;++imp) {
        const auto* name=reinterpret_cast<char*>(base+imp->Name);
        const int index=!_stricmp(name,"KERNEL32.dll")?0:!_stricmp(name,"USER32.dll")?1:graphics&&!_stricmp(name,"dxgi.dll")?2:-1;
        if(index<0||(inputOnly&&index!=1))continue;
        auto* original=reinterpret_cast<uint64_t*>(base+imp->FirstThunk);
        size_t count=0;while(count<4090&&original[count])++count;
        if(count==4090)return false;
        sizes[index]=(count+1)*8;
        memcpy(storage[index].data()+offset,original,sizes[index]);
        memcpy(baseline[index].data(),storage[index].data()+offset,sizes[index]);
        const auto relative=storage[index].data()+offset-base;
        if(relative<0 || static_cast<size_t>(relative)+sizes[index]>nt->OptionalHeader.SizeOfImage)return false;
        DWORD old=0,unused=0;
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),PAGE_READWRITE,&old))return false;
        imp->FirstThunk=static_cast<DWORD>(relative);
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),old,&unused))return false;
        if(reinterpret_cast<uintptr_t>(storage[index].data()+offset)%8!=(inputOnly?0u:4u))return false;
        ++found;
    }
    return found==(inputOnly?1:tables);
}
// dxginame.1: only the dxgi.dll table moves, four bytes off an eight-byte boundary, and its factory slots hold
// `entries` (CreateDXGIFactory, 1 and 2): what Windows binds there when the candidate is that dxgi.dll. The slots the
// candidate took when it was loaded with this executable are then out of the import table.
inline std::array<unsigned char*,3> factories{};
inline bool RelocateFactories(const std::array<void*,3>& entries) {
    constexpr const char* names[]{"CreateDXGIFactory","CreateDXGIFactory1","CreateDXGIFactory2"};
    auto* base=reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos=reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    const auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
    auto* imports=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for(auto* imp=imports;imp->Name;++imp) {
        if(_stricmp(reinterpret_cast<char*>(base+imp->Name),"dxgi.dll"))continue;
        if(!imp->OriginalFirstThunk)return false;
        const auto* bound=reinterpret_cast<uint64_t*>(base+imp->FirstThunk);
        const auto* lookup=reinterpret_cast<uint64_t*>(base+imp->OriginalFirstThunk);
        size_t count=0;while(count<4090&&bound[count])++count;
        if(count==4090)return false;
        unsigned char* const moved=storage[2].data()+4;
        memcpy(moved,bound,(count+1)*8);
        unsigned found=0;
        for(size_t i=0;i<count;++i) {
            if(IMAGE_SNAP_BY_ORDINAL64(lookup[i]))continue;
            const auto* symbol=reinterpret_cast<const char*>(base+lookup[i]+2);
            for(size_t n=0;n<3;++n) {
                if(strcmp(symbol,names[n]))continue;
                memcpy(moved+i*8,&entries[n],8);
                factories[n]=moved+i*8;
                ++found;
            }
        }
        DWORD old=0,unused=0;
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),PAGE_READWRITE,&old))return false;
        imp->FirstThunk=static_cast<DWORD>(moved-base);
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),old,&unused))return false;
        return found==3 && reinterpret_cast<uintptr_t>(moved)%8==4;
    }
    return false;
}
// packeddx11.1 (GitHub 269): a packed DirectX 11 game's import tables. Those of d3d11.dll (0) and dxgi.dll (1) move two
// bytes off an eight-byte boundary, into a section whose header calls it code, as a packer's own section is. Unchanged()
// covers both.
inline bool RelocatePacked() {
    tables=2;offset=2;inputOnly=false;
    auto* base=reinterpret_cast<unsigned char*>(GetModuleHandleW(nullptr));
    const auto* dos=reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
    auto* imports=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    unsigned found=0;
    DWORD old=0,unused=0;
    for(auto* imp=imports;imp->Name;++imp) {
        const auto* name=reinterpret_cast<char*>(base+imp->Name);
        const int index=!_stricmp(name,"d3d11.dll")?0:!_stricmp(name,"dxgi.dll")?1:-1;
        if(index<0)continue;
        const auto* bound=reinterpret_cast<uint64_t*>(base+imp->FirstThunk);
        size_t count=0;while(count<4000&&bound[count])++count;
        if(count==4000||!imp->OriginalFirstThunk)return false;
        sizes[index]=(count+1)*8;
        memcpy(storage[index].data()+offset,bound,sizes[index]);
        memcpy(baseline[index].data(),bound,sizes[index]);
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),PAGE_READWRITE,&old))return false;
        imp->FirstThunk=static_cast<DWORD>(storage[index].data()+offset-base);
        if(!VirtualProtect(&imp->FirstThunk,sizeof(DWORD),old,&unused))return false;
        ++found;
    }
    auto* section=IMAGE_FIRST_SECTION(nt);
    const auto rva=static_cast<DWORD>(storage[0].data()-base);
    for(unsigned i=0;i<nt->FileHeader.NumberOfSections;++i,++section) {
        if(rva<section->VirtualAddress||rva-section->VirtualAddress>=section->Misc.VirtualSize)continue;
        if(!VirtualProtect(section,sizeof(*section),PAGE_READWRITE,&old))return false;
        section->Characteristics|=IMAGE_SCN_CNT_CODE|IMAGE_SCN_MEM_EXECUTE;
        return VirtualProtect(section,sizeof(*section),old,&unused)&&found==2;
    }
    return false;
}
inline void* Factory(size_t index) {
    void* entry=nullptr;
    if(factories[index])memcpy(&entry,factories[index],sizeof(entry));
    return entry;
}
inline bool Unchanged(){
    for(size_t i=0;i<tables;++i){
        if(inputOnly&&i!=1)continue;
        if(!sizes[i]||memcmp(storage[i].data()+offset,baseline[i].data(),sizes[i]))return false;
    }
    if(inputProtection){
        MEMORY_BASIC_INFORMATION memory{};
        if(!VirtualQuery(storage[1].data()+offset,&memory,sizeof(memory))||memory.Protect!=inputProtection)return false;
    }
    if(graphicsProtection){
        MEMORY_BASIC_INFORMATION memory{};
        if(!VirtualQuery(storage[2].data()+offset,&memory,sizeof(memory))||memory.Protect!=graphicsProtection)return false;
    }
    return true;
}
}
