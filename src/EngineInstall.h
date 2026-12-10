#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <functional>
#include <memory>
#include "InstallProgress.h"
#if JUCE_MAC
#include "EngineInstallMac.h"
#else
namespace ba_install {
using namespace juce;
constexpr int64 modelBytes=90554649;
inline File root(){return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("BASample");}
inline File systemTool(const String& name){return File(SystemStats::getEnvironmentVariable("SystemRoot","C:\\Windows")).getChildFile("System32").getChildFile(name);}
inline File active(const String& kind){auto base=root().getChildFile("Engines-023");auto id=base.getChildFile(kind+".active").loadFileAsString().trim();if((id.length()!=32&&id.length()!=36)||!id.containsOnly("0123456789abcdefABCDEF-"))return {};return base.getChildFile(kind+"-"+id);}
inline bool validNative(const File& d){return d.isDirectory()&&d.getChildFile("ba_stems_native.exe").existsAsFile()&&d.getChildFile("onnxruntime.dll").existsAsFile()&&d.getChildFile("DirectML.dll").existsAsFile()&&d.getChildFile("htdemucs.onnx").getSize()==modelBytes;}
inline File nativeDir(){auto f=active("ai");if(validNative(f))return f;return root().getChildFile("native-stems");}
inline bool aiReady(){return validNative(nativeDir());}
inline bool internalReady(){return aiReady()&&nativeDir().getChildFile("palm_stems.dll").existsAsFile();}
inline File videoTool(){auto d=active("video");if(d.isDirectory()&&d.getChildFile("ffmpeg.exe").existsAsFile())return d.getChildFile("ffmpeg.exe");auto old=root().getChildFile("tools/ffmpeg.exe");return old.existsAsFile()?old:File();}
inline File assets(){auto f=File::getSpecialLocation(File::currentApplicationFile);if(!f.isDirectory())f=f.getParentDirectory();for(int i=0;i<4&&f!=File();++i){if(f.isDirectory()&&f.hasFileExtension("vst3")){auto a=f.getChildFile("Contents/Resources/BAEngines-026");if(a.isDirectory())return a;}auto p=f.getParentDirectory();if(p==f)break;f=p;}auto common=SystemStats::getEnvironmentVariable("CommonProgramW6432",SystemStats::getEnvironmentVariable("CommonProgramFiles","C:\\Program Files\\Common Files"));return File(common).getChildFile("VST3/BA Sample.vst3/Contents/Resources/BAEngines-026");}
inline bool allReady(){return internalReady()&&videoTool().existsAsFile();}
// Stable per-user processing preference, independent of engine installation directories.
inline File stemModeFile(){return root().getChildFile("stem-processing-mode.txt");}
inline int stemMode(){auto s=stemModeFile().loadFileAsString().trim();if(s=="auto")return 1;if(s=="cpu")return 2;if(s=="low")return 3;
#if JUCE_WINDOWS
if(s=="gpu")return 4;
#endif
if(root().getChildFile("STEMS_LOW_MEMORY.txt").existsAsFile())return 3;if(nativeDir().getChildFile("CPU_ONLY.txt").existsAsFile())return 2;return 1;}
inline bool setStemMode(int mode){if(mode<1||mode>4)return false;
#if !JUCE_WINDOWS
if(mode==4)return false;
#endif
if(root().createDirectory().failed())return false;return stemModeFile().replaceWithText(mode==1?"auto":mode==2?"cpu":mode==3?"low":"gpu");}
inline File setupSeen(){return root().getChildFile("first-setup-067.txt");}
inline bool rememberSetup(){return root().createDirectory().wasOk()&&setupSeen().replaceWithText("configured");}
class Installer {
public:
 ~Installer(){cancel();if(worker.joinable())worker.join();}
 bool running()const{return busy.load();}
 String message(){std::lock_guard<std::mutex> l(mu);return status;}
 int percent()const{return progress.load();}
 bool succeeded()const{return success.load();}
 void clear(){if(!running()){report({});progress=0;success=false;}}
 void cancel(){cancelled=true;}
 void start(bool ai,bool onlyMissing=false){if(busy.exchange(true))return;if(worker.joinable())worker.join();cancelled=false;success=false;progress=0;report("Preparing installation...");try{worker=std::thread([this,ai,onlyMissing]{try{InterProcessLock lock("BA.Sample.EngineInstall.023");if(!lock.enter(0))throw std::runtime_error("Another PALM instance is installing engines - retry when it finishes");struct Unlock{InterProcessLock& l;~Unlock(){l.exit();}} unlock{lock};auto base=root().getChildFile("Engines-023");if(base.createDirectory().failed())throw std::runtime_error("Cannot create user engine directory");if(!ai||!videoTool().existsAsFile())installVideo(base);setProgress(20);if(ai&&(!onlyMissing||!internalReady()))installAI(base);check();if(ai&&!internalReady())throw std::runtime_error("Native AI runtime missing");if(!videoTool().existsAsFile())throw std::runtime_error("Video runtime missing");report(ai?"All engines ready":"Video engine ready");progress=100;success=true;}catch(const std::exception& e){report(String(e.what()));}catch(...){report("Engine installation failed");}busy=false;});}catch(...){report("Cannot start installer - retry");busy=false;}}

private:
 void setProgress(int n){progress=palm_setup::advance(progress.load(),n);}
 void report(String s){std::lock_guard<std::mutex> l(mu);status=std::move(s);}
 void check(){if(cancelled.load())throw std::runtime_error("Engine installation cancelled - retry to resume model download");}
 void copy(const File& src,const File& dst,int begin=-1,int end=-1){if(!src.existsAsFile())throw std::runtime_error("Missing bundled engine file");{FileInputStream in(src);FileOutputStream out(dst);if(!in.openedOk()||!out.openedOk()||!out.setPosition(0)||out.truncate().failed())throw std::runtime_error("Cannot open engine files");const auto total=src.getSize();int64 done=0;HeapBlock<char> buffer(256*1024);while(done<total){check();int n=in.read(buffer.getData(),(int)jmin<int64>(256*1024,total-done));if(n<=0||!out.write(buffer.getData(),(size_t)n))throw std::runtime_error("Engine file copy failed");done+=n;if(begin>=0)setProgress(palm_setup::part(begin,end,done,total));}out.flush();if(out.getStatus().failed())throw std::runtime_error("Engine flush failed");}if(!src.hasIdenticalContentTo(dst))throw std::runtime_error("Engine file verification failed");}

 bool run(const StringArray& cmd,int limitMs,std::function<void()> progress={}){check();ChildProcess p;if(!p.start(cmd,0))return false;int elapsed=0;while(!p.waitForProcessToFinish(200)){if(cancelled.load()||elapsed>=limitMs){p.kill();p.waitForProcessToFinish(2000);check();return false;}elapsed+=200;if(progress)progress();}check();return p.getExitCode()==0;}
 bool hash(const File& f){if(f.getSize()!=modelBytes)return false;ChildProcess p;if(!p.start({systemTool("certutil.exe").getFullPathName(),"-hashfile",f.getFullPathName(),"SHA256"},ChildProcess::wantStdOut))return false;int ticks=0;while(!p.waitForProcessToFinish(100)){if(cancelled.load()||++ticks>300){p.kill();check();return false;}}auto s=p.readAllProcessOutput();if(p.getExitCode()!=0)return false;for(auto line:StringArray::fromLines(s))if(line.removeCharacters(" \t\r").equalsIgnoreCase("1bd0abd2fa6e84bcf441fcc81e5e3a6049cf1c0f99d3da337c79d7d860b41576"))return true;return false;}
 void publish(const File& base,const String& kind,const String& id){check();if(!base.getChildFile(kind+".active").replaceWithText(id))throw std::runtime_error("Cannot activate new engine");}
 void installVideo(const File& base){report("Video engine: copying bundled FFmpeg...");auto id=Uuid().toString();auto stage=base.getChildFile("video-"+id);if(stage.createDirectory().failed())throw std::runtime_error("Cannot create video engine directory");try{auto exe=stage.getChildFile("ffmpeg.exe");copy(assets().getChildFile("video/ffmpeg.exe"),exe,0,17);setProgress(18);report("Video engine: checking FFmpeg...");if(!run({exe.getFullPathName(),"-version"},15000))throw std::runtime_error("FFmpeg self-test failed");publish(base,"video",id);}catch(...){stage.deleteRecursively();throw;}}
 void installAI(const File& base){auto id=Uuid().toString();auto stage=base.getChildFile("ai-"+id);if(stage.createDirectory().failed())throw std::runtime_error("Cannot create AI engine directory");try{report("AI engine: copying native runtime...");auto src=assets().getChildFile("ai");auto files=src.findChildFiles(File::findFiles,false,"*.dll");files.add(src.getChildFile("ba_stems_native.exe"));int64 total=0,done=0;for(auto f:files)total+=f.getSize();for(auto f:files){int from=palm_setup::part(20,35,done,total);done+=f.getSize();copy(f,stage.getChildFile(f.getFileName()),from,palm_setup::part(20,35,done,total));}setProgress(35);if(!stage.getChildFile("palm_stems.dll").existsAsFile()||!stage.getChildFile("onnxruntime.dll").existsAsFile()||!stage.getChildFile("DirectML.dll").existsAsFile())throw std::runtime_error("Bundled ONNX/DirectML runtime missing");auto model=stage.getChildFile("htdemucs.onnx"),old=nativeDir().getChildFile("htdemucs.onnx"),part=base.getChildFile("htdemucs.onnx.part");report("AI engine: checking existing model...");if(hash(old))copy(old,model,35,85);else{if(part.getSize()>modelBytes||(part.getSize()==modelBytes&&!hash(part)))part.deleteFile();if(!hash(part)){auto dl=[&](bool resume){StringArray args={systemTool("curl.exe").getFullPathName(),"--fail","--location","--silent","--connect-timeout","15","--max-time","900","--max-filesize",String(modelBytes),"--proto","=https","--proto-redir","=https"};if(resume){args.add("--continue-at");args.add("-");}args.add("--output");args.add(part.getFullPathName());args.add("https://huggingface.co/Healthykid/htdemucs-onnx/resolve/main/htdemucs_htd_core_L343980_f16w.onnx");return run(args,920000,[&]{setProgress(palm_setup::part(35,80,part.getSize(),modelBytes));report("AI model: "+String(jlimit(0,100,(int)(100*part.getSize()/modelBytes)))+"% downloaded");});};bool resumed=part.getSize()>0;if(!dl(resumed)){check();if(!resumed)throw std::runtime_error("Model download failed - click Install AI to retry");part.deleteFile();if(!dl(false))throw std::runtime_error("Model download failed - click Install AI to retry");}}report("AI model: verifying SHA-256...");if(!hash(part)){part.deleteFile();throw std::runtime_error("Model integrity verification failed");}setProgress(81);copy(part,model,81,85);}check();setProgress(85);report("AI engine: testing low-memory CPU inference...");auto test=stage.getChildFile("smoke");if(test.createDirectory().failed())throw std::runtime_error("Cannot create test directory");auto wav=test.getChildFile("test.wav"),out=test.getChildFile("out"),log=root().getChildFile("Engines-023/install-test.log");auto ff=videoTool();if(!run({ff.getFullPathName(),"-nostdin","-loglevel","error","-y","-f","lavfi","-i","sine=frequency=440:sample_rate=44100:duration=1","-ac","2","-c:a","pcm_f32le",wav.getFullPathName()},30000))throw std::runtime_error("AI engine test audio failed");setProgress(89);if(!run({stage.getChildFile("ba_stems_native.exe").getFullPathName(),wav.getFullPathName(),out.getFullPathName(),test.getChildFile("progress.txt").getFullPathName(),log.getFullPathName(),model.getFullPathName(),"low"},600000,[&]{auto line=test.getChildFile("progress.txt").loadFileAsString().trim();if(line.isNotEmpty())report("AI self-test: "+line);}))throw std::runtime_error("AI inference test failed - see Engines-023/install-test.log");setProgress(95);AudioFormatManager fm;fm.registerBasicFormats();for(auto n:{"vocals.wav","other.wav","bass.wav","drums.wav"}){std::unique_ptr<AudioFormatReader> r(fm.createReaderFor(out.getChildFile(n)));if(!r||r->lengthInSamples!=44100||r->numChannels!=2||r->sampleRate!=44100)throw std::runtime_error("AI self-test: invalid output stems");}setProgress(98);test.deleteRecursively();if(nativeDir().getChildFile("CPU_ONLY.txt").existsAsFile())stage.getChildFile("CPU_ONLY.txt").create();if(nativeDir().getChildFile("EXTERNAL_ONLY.txt").existsAsFile())stage.getChildFile("EXTERNAL_ONLY.txt").create();publish(base,"ai",id);part.deleteFile();}catch(...){stage.deleteRecursively();throw;}}
 std::atomic<int> progress{0};std::atomic<bool> busy{false},cancelled{false},success{false};std::mutex mu;String status;std::thread worker;
};
}

#endif
