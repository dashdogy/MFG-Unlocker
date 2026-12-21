// dlss5import.1: other DLSS 5 mods' saved settings as presets (dlss5_import.h).
#include "dlss5_import.h"
#include "dlss5_other_mod.h"
#include <cstdio>
#include <cstdlib>
unsigned checks=0;
#define CHECK(c) do{++checks;if(!(c)){std::fprintf(stderr,"FAIL line %u: %s\n",__LINE__,#c);std::exit(1);}}while(0)
using namespace dlss5;
using namespace dlss5::other_mods;

bool Near(float a,float b){return std::abs(a-b)<0.0005f;}
uint32_t U(Stage stage){return static_cast<uint32_t>(stage);}

// The RenoDX DLSS add-on's sections as it saved them in Subnautica 2's ReShade.ini (5 Dec 2026), with ReShade's own.
const char* const kSubnautica2=
 "[ADDON]\r\nDisabledAddons=\r\n\r\n[GENERAL]\r\nEffectSearchPaths=.\\reshade-shaders\\Shaders\\**\r\n\r\n"
 "[RENODX-DLSS]\r\nDirectNeuralRenderingDiffuseWhiteNits=100\r\nDirectNeuralRenderingDiffuseWhiteOverride=0\r\n"
 "DirectNeuralRenderingEncoding=0\r\nDirectNeuralRenderingHookStage=0\r\nDirectNeuralRenderingReuseDlssUpscalingResources=1\r\n"
 "DirectNeuralRenderingUiCorrectionMode=0\r\nDLSSAutoExposure=0\r\nDLSSPresetBalanced=0\r\nDLSSQualityMode=0\r\nOptionsMode=0\r\n\r\n"
 "[RENODX-DLSS-preset1]\r\nDirectNeuralRenderingAutoMask=1\r\nDirectNeuralRenderingBlockHudless=1\r\n"
 "DirectNeuralRenderingDownsampleFilter=0\r\nDirectNeuralRenderingExposure=1\r\nDirectNeuralRenderingExposureMode=1\r\n"
 "DirectNeuralRenderingFilterDomain=0\r\nDirectNeuralRenderingIntensity=1\r\nDirectNeuralRenderingLocalStructureStrength=0.7\r\n"
 "DirectNeuralRenderingLocalToneStrength=0.3\r\nDirectNeuralRenderingPassCount=1\r\nDirectNeuralRenderingPreset=2\r\n"
 "DirectNeuralRenderingProcessingScale=100\r\nDirectNeuralRenderingScaleReconstruction=0\r\nDirectNeuralRenderingSignalEncoding=0\r\n"
 "DirectNeuralRenderingSkinStructureStrength=0.5\r\nDirectNeuralRenderingStyle=0\r\nDirectNeuralRenderingUpsampleFilter=0\r\n";

int main(){
 const Settings baseline=presets::Baseline();
 // The INI reader: sections and keys without case, comments, a byte order mark, spaces, the first of a repeated key.
 {
  const auto values=ParseIni("\xEF\xBB\xBF[One]\r\n; a=9\r\n# b=9\r\n  Key = Value \r\nkey=second\r\nnokey\r\n=x\r\n[ two ]\nb=2");
  CHECK(values.size()==3);
  CHECK(Lookup(values,"one","KEY")&&*Lookup(values,"one","KEY")=="Value");
  CHECK(Lookup(values,"Two","B")&&*Lookup(values,"Two","B")=="2");
  CHECK(!Lookup(values,"One","a")&&!Lookup(values,"One","b")&&!Lookup(values,"Three","b"));
  CHECK(HasSection(values,"TWO")&&!HasSection(values,"Three"));
  CHECK(ParseIni("key=before any section").empty());
  float number=0.0f;bool flag=false;
  CHECK(ParseNumber("0.7",number)&&Near(number,0.7f));CHECK(ParseNumber("+1.5",number)&&number==1.5f);
  CHECK(ParseNumber("-1",number)&&number==-1.0f);CHECK(ParseNumber("0.700000",number)&&Near(number,0.7f));
  CHECK(!ParseNumber("auto",number)&&!ParseNumber("",number)&&!ParseNumber("1x",number)&&!ParseNumber("nan",number)&&!ParseNumber("inf",number));
  CHECK(ParseFlag("1",flag)&&flag);CHECK(ParseFlag("False",flag)&&!flag);CHECK(ParseFlag("TRUE",flag)&&flag);
  CHECK(ParseFlag("0",flag)&&!flag);CHECK(!ParseFlag("auto",flag)&&!ParseFlag("2",flag));
 }

 // RenoDX DLSS, Subnautica 2: one slot, named without its number; Hook Method Off keeps Auto; every choice one to one.
 {
  std::vector<Found> found;FromReShade(kSubnautica2,found);
  CHECK(found.size()==1);
  const Found& slot=found[0];
  CHECK(slot.key=="renodx-dlss-preset1"&&slot.name=="RenoDX DLSS");
  const Settings& s=slot.settings;
  CHECK(s.stage==U(Stage::eAuto));CHECK(s.resources==1&&s.uiCorrection==0&&s.encoding==0);
  CHECK(s.diffuseWhite==100.0f&&!s.diffuseWhiteOverride);
  CHECK(s.intensity==1.0f&&s.model==0&&Near(s.structure,0.7f)&&Near(s.tone,0.3f)&&s.characterMask&&Near(s.character,0.5f));
  CHECK(s.scale==100.0f&&s.domain==0&&s.downsample==0&&s.upsample==0&&s.reconstruction==0);
  CHECK(s.preset==2&&s.passes==1&&s.signal==0&&s.blockHudless&&s.exposure==1.0f&&s.exposureMode==1);
  // What the add-on does not have stays at the baseline.
  CHECK(s.blend==baseline.blend&&s.laterCustom==baseline.laterCustom&&s.boost==baseline.boost);
  CHECK(!s.enabled);
 }
 // MSFS 2024's: Hook Method Upscaled (2); three slots are numbered and each takes the add-on-wide settings.
 {
  std::string ini=kSubnautica2;
  ini.replace(ini.find("HookStage=0"),11,"HookStage=2");
  ini+="\r\n[RENODX-DLSS-preset3]\r\nDirectNeuralRenderingStyle=2\r\nDirectNeuralRenderingPassCount=3\r\n"
   "DirectNeuralRenderingUpsampleFilter=3\r\nDirectNeuralRenderingPreset=7\r\nDirectNeuralRenderingProcessingScale=0\r\n";
  std::vector<Found> found;FromReShade(ini,found);
  CHECK(found.size()==2);
  CHECK(found[0].name=="RenoDX DLSS #1"&&found[1].name=="RenoDX DLSS #3"&&found[1].key=="renodx-dlss-preset3");
  CHECK(found[0].settings.stage==U(Stage::eUpscaled)&&found[1].settings.stage==U(Stage::eUpscaled));
  const Settings& s=found[1].settings;
  CHECK(s.model==2&&s.passes==3&&s.resources==1);
  // A choice the add-on does not have (Upsample 3 is ours only, Preset 7) keeps the baseline; 0 % is the minimum extent.
  CHECK(s.upsample==baseline.upsample&&s.preset==baseline.preset&&s.scale==0.0f);
  CHECK(s.intensity==baseline.intensity&&s.structure==baseline.structure);
 }
 // The add-on-wide section alone is no preset; neither is another RenoDX add-on's.
 {
  std::vector<Found> found;
  FromReShade("[RENODX-DLSS]\nDirectNeuralRenderingHookStage=2\n[renodx-preset1]\nToneMapType=3\n",found);
  CHECK(found.empty());
  FromReShade("",found);CHECK(found.empty());
 }

 // RenoDX DLSS5 (the DLSS5 Easy Installer's add-on): one flat section of NR keys.
 {
  std::vector<Found> found;
  FromReShade("[RenoDX.DLSS5]\nEnableHooks=1\nNeuralUplift=1\nNRPreset=1\nNRStyle=2\nNRIntensity=0.800000\nNRLocalTone=0.4\n"
   "NRLocalStructure=1.2\nNRSkinStructure=-1\nNRAutoMask=0\nNRUICorrection=1\nNRPreUpscale=1\nNRPasses=2\n"
   "NRTransferStrength=0.5\nNRColorStrength=0.25\nNRPaperWhiteScale=2\n",found);
  CHECK(found.size()==1);
  const Found& mod=found[0];
  CHECK(mod.key=="renodx-dlss5"&&mod.name=="RenoDX DLSS5");
  const Settings& s=mod.settings;
  CHECK(s.preset==1&&s.model==2&&Near(s.intensity,0.8f)&&Near(s.tone,0.4f)&&Near(s.structure,1.2f)&&s.character==-1.0f);
  CHECK(!s.characterMask&&s.uiCorrection==static_cast<uint32_t>(UiCorrection::eOn)&&s.stage==U(Stage::eRender)&&s.passes==2);
  // Its transfer, colour and paper white keys have no match: the baseline stays.
  CHECK(s.blend==baseline.blend&&s.color==baseline.color&&s.diffuseWhite==baseline.diffuseWhite);
  found.clear();
  FromReShade("[RenoDX.DLSS5]\nNRUICorrection=0\nNRPreUpscale=0\n",found);
  CHECK(found.size()==1&&found[0].settings.uiCorrection==static_cast<uint32_t>(UiCorrection::eOff));
  CHECK(found[0].settings.stage==U(Stage::eUpscaled));
  // Only its hook switches: nothing to import.
  found.clear();FromReShade("[RenoDX.DLSS5]\nEnableHooks=2\nDX11Source=native\n",found);CHECK(found.empty());
  // Both add-ons in one ReShade.ini: RenoDX DLSS first.
  found.clear();FromReShade(std::string(kSubnautica2)+"[RenoDX.DLSS5]\nNRStyle=1\n",found);
  CHECK(found.size()==2&&found[0].name=="RenoDX DLSS"&&found[1].name=="RenoDX DLSS5");
 }

 // OptiScaler with DLSS 5: [DlssNr], "auto" is the build's default.
 {
  std::vector<Found> found;
  // As the build ships it: every value auto, Neural Rendering not turned on. Not the player's settings.
  FromOptiScaler("[Upscalers]\nDx12Upscaler=auto\n[DlssNr]\nEnabled=auto\nPreset=auto\nStyle=auto\nIntensity=auto\nPasses=auto\n",found);
  CHECK(found.empty());
  FromOptiScaler("[Upscalers]\nDx12Upscaler=xess\n",found);CHECK(found.empty());
  // Turned on with its defaults: our baseline look, before upscaling (its RunBeforeSR default).
  FromOptiScaler("[DlssNr]\r\nEnabled=true\r\nRunBeforeSR=auto\r\nIntensity=auto\r\n",found);
  CHECK(found.size()==1&&found[0].key=="optiscaler-dlssnr"&&found[0].name=="OptiScaler NR");
  {
   Settings expected=baseline;expected.stage=U(Stage::eRender);
   CHECK(found[0].settings==Sanitized(expected));
  }
  found.clear();
  FromOptiScaler(";DLSS 5\n[dlssnr]\nenabled=false\nPreset=1\nStyle=2\nIntensity=2.0\nLocalStructure=1.5\nLocalTone=0.5\n"
   "SkinStructure=-1\nAutoMask=false\nPasses=2\nPass2LocalStructure=0.75\nPass2Style=auto\nTransferStrength=1.5\n"
   "ColourStrength=0.5\nHaloSuppression=0.5\nHaloBrightSuppression=0.25\nHaloRadius=3\nWorkingScale=0.75\nTransfer=5\n"
   "RunBeforeSR=false\nScalingDownscaler=4\nDebugView=3\n",found);
  CHECK(found.size()==1);
  const Settings& s=found[0].settings;
  // Intensity above 1 is clamped (the provider's own limit); 0.75 of the frame is 75 %.
  CHECK(s.preset==1&&s.model==2&&s.intensity==1.0f&&s.structure==1.5f&&s.tone==0.5f&&s.character==-1.0f&&!s.characterMask);
  CHECK(s.passes==2&&s.blend==1.5f&&s.color==0.5f&&s.haloDark==0.5f&&s.haloBright==0.25f&&s.haloRadius==3);
  CHECK(s.scale==75.0f&&s.upsample==static_cast<uint32_t>(UpsampleFilter::eEdgeAware)&&s.stage==U(Stage::eUpscaled));
  // Later passes: Pass2 values, else pass 1's, except Tone, which is 0 there when auto.
  CHECK(s.laterCustom&&s.laterModel==2&&s.laterStructure==0.75f&&s.laterTone==0.0f&&s.laterIntensity==1.0f&&s.laterCharacter==-1.0f);
  // Debug view is not part of a preset.
  CHECK(s.debugView==baseline.debugView);
  found.clear();
  FromOptiScaler("[DlssNr]\nIntensity=0.5\nFinishedPicture=true\nRunBeforeSR=true\nTransfer=1\nStyle=1.5\nPasses=9\n",found);
  CHECK(found.size()==1);
  CHECK(found[0].settings.stage==U(Stage::ePresent)&&found[0].settings.upsample==baseline.upsample);
  CHECK(found[0].settings.model==baseline.model&&found[0].settings.passes==baseline.passes&&!found[0].settings.laterCustom);
 }

 // Marks: written after the codes, read back, comments to the presets file's reader.
 {
  std::vector<Mark> marks;
  CHECK(SetMark(marks,"renodx-dlss-preset1",0x0123ABCDu));CHECK(!SetMark(marks,"renodx-dlss-preset1",0x0123ABCDu));
  CHECK(SetMark(marks,"optiscaler-dlssnr",0));CHECK(SetMark(marks,"renodx-dlss-preset1",7));
  CHECK(!SetMark(marks,"Bad Key",1)&&marks.size()==2);
  CHECK(Marked(marks,"renodx-dlss-preset1",7)&&!Marked(marks,"renodx-dlss-preset1",8)&&!Marked(marks,"renodx-dlss5",7));
  std::vector<presets::Entry> entries(1);
  entries[0].readable=presets::Decode(presets::Encode(baseline,"Mine"),entries[0].preset)==presets::Error::eNone;
  const std::string content=presets::WriteStore(entries)+WriteMarks(marks);
  CHECK(content.find("# imported renodx-dlss-preset1 00000007\r\n")!=std::string::npos);
  CHECK(content.find("# imported optiscaler-dlssnr 00000000\r\n")!=std::string::npos);
  const auto back=ParseMarks(content);
  CHECK(back.size()==2&&back[0].key=="renodx-dlss-preset1"&&back[0].fingerprint==7&&back[1].key=="optiscaler-dlssnr");
  const auto stored=presets::ParseStore(content);
  CHECK(stored.size()==1&&stored[0].readable&&stored[0].preset.name=="Mine");
  // Damaged mark lines are left out; the first of a repeated key counts.
  const auto damaged=ParseMarks("# imported x 1234567\n# imported Y 12345678\n# imported z 1234567G\n# imported a 0000000A\n"
   "# imported a 0000000B\n#imported b 00000001\n# imported c  00000001\n");
  CHECK(damaged.size()==1&&damaged[0].key=="a"&&damaged[0].fingerprint==10);
 }

 // Adding: on its own once per change of the other mod's settings; From mods whenever no saved preset has them.
 {
  std::vector<Found> found;FromReShade(kSubnautica2,found);
  std::vector<presets::Entry> entries;std::vector<Mark> marks;
  Result result=Add(entries,marks,found,false);
  CHECK(result.changed&&result.added.size()==1&&result.added[0]=="RenoDX DLSS"&&!result.full);
  CHECK(entries.size()==1&&entries[0].readable&&entries[0].preset.name=="RenoDX DLSS");
  CHECK(presets::Records(entries[0].preset.settings)==presets::Records(found[0].settings));
  CHECK(Marked(marks,"renodx-dlss-preset1",Fingerprint(found[0].settings)));
  // The next launch: nothing new.
  result=Add(entries,marks,found,false);CHECK(!result.changed&&result.added.empty());
  // Deleted by the player: it does not come back on its own, From mods brings it back.
  entries.clear();
  result=Add(entries,marks,found,false);CHECK(!result.changed&&entries.empty());
  result=Add(entries,marks,found,true);CHECK(result.changed&&result.added.size()==1&&entries.size()==1);
  // From mods with it saved already: nothing added.
  result=Add(entries,marks,found,true);CHECK(!result.changed&&result.added.empty()&&result.saved);
  // The other mod's settings changed: added on its own under a numbered name, the earlier one kept.
  found[0].settings.tone=0.9f;
  result=Add(entries,marks,found,false);
  CHECK(result.added.size()==1&&result.added[0]=="RenoDX DLSS (2)"&&entries.size()==2);
  // Codes keep half floats: 0.9 comes back within 0.0005.
  CHECK(Near(entries[1].preset.settings.tone,0.9f)&&Near(entries[0].preset.settings.tone,0.3f));
  // Settings a saved preset of the player's already has: no new preset, marked so it stays so.
  found[0].settings.tone=0.1f;
  std::vector<presets::Entry> own(1);
  own[0].readable=presets::Decode(presets::Encode(found[0].settings,"Mine"),own[0].preset)==presets::Error::eNone;
  std::vector<Mark> fresh;
  result=Add(own,fresh,found,false);
  CHECK(result.saved&&result.changed&&result.added.empty()&&own.size()==1&&Marked(fresh,"renodx-dlss-preset1",Fingerprint(found[0].settings)));
  // A full list: left out and not marked, so it is added once there is room.
  std::vector<presets::Entry> full;
  for(size_t index=0;index!=presets::kMaxPresets;++index){
   Settings s=baseline;s.exposure=1.0f+static_cast<float>(index)/16.0f;
   presets::Entry entry;entry.readable=presets::Decode(presets::Encode(s,"P"+std::to_string(index)),entry.preset)==presets::Error::eNone;
   full.push_back(std::move(entry));
  }
  std::vector<Mark> none;
  result=Add(full,none,found,false);CHECK(result.full&&!result.changed&&none.empty()&&full.size()==presets::kMaxPresets);
  full.pop_back();
  result=Add(full,none,found,false);CHECK(!result.full&&result.added.size()==1&&full.size()==presets::kMaxPresets);
 }
 // dlss5import.2: which loaded module is a RenoDX DLSS add-on, and whether each mod's own settings turn its DLSS 5 on.
 {
  using other_mod::Mod;
  CHECK(other_mod::FromModuleName(L"renodx-dlss.addon64")==Mod::eRenoDxDlss);
  CHECK(other_mod::FromModuleName(L"RenoDX-DLSS (1).addon64")==Mod::eRenoDxDlss);
  CHECK(other_mod::FromModuleName(L"renodx-dlss5++.addon64")==Mod::eRenoDxDlss5);
  CHECK(other_mod::FromModuleName(L"renodx-dlss5 (1).ADDON64")==Mod::eRenoDxDlss5);
  CHECK(other_mod::FromModuleName(L"renodx-dlss.addon32")==Mod::eRenoDxDlss&&other_mod::FromModuleName(L"renodx-dlss.dll")==Mod::eRenoDxDlss);
  CHECK(other_mod::FromModuleName(L"renodx-cp2077.addon64")==Mod::eNone&&other_mod::FromModuleName(L"renodx-dlss.ini")==Mod::eNone);
  CHECK(other_mod::FromModuleName(L"nvngx_dlssnr.dll")==Mod::eNone&&other_mod::FromModuleName(L"")==Mod::eNone);
  CHECK(std::string(other_mod::Name(Mod::eRenoDxDlss))=="RenoDX DLSS"&&std::string(other_mod::Name(Mod::eOptiScalerNr))=="OptiScaler NR");
  CHECK(!other_mod::Name(Mod::eNone)&&!other_mod::Name(Mod::eFeature));
  // RenoDX DLSS: Subnautica 2's Hook Method is Off (0); MSFS 2024's Upscaled (2); absent is its default, Off.
  CHECK(!other_mod::RenoDxDlssOn(kSubnautica2));
  std::string upscaled=kSubnautica2;upscaled.replace(upscaled.find("HookStage=0"),11,"HookStage=2");
  CHECK(other_mod::RenoDxDlssOn(upscaled));
  CHECK(other_mod::RenoDxDlssOn("[RENODX-DLSS]\nDirectNeuralRenderingHookStage=3\n"));
  CHECK(!other_mod::RenoDxDlssOn("")&&!other_mod::RenoDxDlssOn("[RENODX-DLSS]\nDirectNeuralRenderingHookStage=4\n"));
  CHECK(!other_mod::RenoDxDlssOn("[RENODX-DLSS-preset1]\nDirectNeuralRenderingHookStage=2\n"));
  // RenoDX DLSS5: on unless it turns Neural Rendering or every hook off.
  CHECK(other_mod::RenoDxDlss5On("")&&other_mod::RenoDxDlss5On("[RenoDX.DLSS5]\nNeuralUplift=1\nEnableHooks=2\n"));
  CHECK(!other_mod::RenoDxDlss5On("[RenoDX.DLSS5]\nNeuralUplift=0\n")&&!other_mod::RenoDxDlss5On("[RenoDX.DLSS5]\nEnableHooks=0\n"));
  CHECK(!other_mod::RenoDxDlss5On("[renodx.dlss5]\nneuraluplift=false\n"));
  // OptiScaler with DLSS 5: only Enabled=true (its default is false).
  CHECK(other_mod::OptiScalerNrOn("[DlssNr]\r\nEnabled=true\r\n")&&other_mod::OptiScalerNrOn("[dlssnr]\nenabled=1\n"));
  CHECK(!other_mod::OptiScalerNrOn("[DlssNr]\nEnabled=auto\n")&&!other_mod::OptiScalerNrOn("[DlssNr]\nEnabled=false\n"));
  CHECK(!other_mod::OptiScalerNrOn("")&&!other_mod::OptiScalerNrOn("[FrameGen]\nEnabled=true\n"));
 }
 std::printf("dlss5 import: %u checks passed\n",checks);
 return 0;
}
