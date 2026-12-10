#pragma once
namespace ba_install {
using namespace juce;
constexpr int64 modelBytes=90554649;
inline File root(){return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("BASample");}
inline File systemTool(const String&){return File("/usr/bin/curl");}
inline File assets(){
#if defined(__aarch64__) || defined(__arm64__)
 return File("/Library/Application Support/PALM Sampling Engine/Engines/arm64");
#else
 return File("/Library/Application Support/PALM Sampling Engine/Engines/x86_64");
#endif
}
inline File active(const String& kind){auto base=root().getChildFile("Engines-023");auto id=base.getChildFile(kind+".active").loadFileAsString().trim();if((id.length()!=32&&id.length()!=36)||!id.containsOnly("0123456789abcdefABCDEF-"))return {};return base.getChildFile(kind+"-"+id);}
inline File nativeDir(){auto d=active("ai");return d.isDirectory()?d:root().getChildFile("native-stems-mac");}
inline bool aiReady(){return assets().getChildFile("ai/ba_stems_native").existsAsFile()&&nativeDir().getChildFile("htdemucs.onnx").getSize()==modelBytes;}
inline bool internalReady(){return aiReady();}
inline File videoTool(){auto f=assets().getChildFile("video/ffmpeg");return f.existsAsFile()?f:File();}
inline bool allReady(){return aiReady()&&videoTool().existsAsFile();}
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
 bool hash(const File& f){if(f.getSize()!=modelBytes)return false;ChildProcess p;if(!p.start({"/usr/bin/shasum","-a","256",f.getFullPathName()},ChildProcess::wantStdOut))return false;int ticks=0;while(!p.waitForProcessToFinish(100)){if(cancelled.load()||++ticks>300){p.kill();check();return false;}}auto s=p.readAllProcessOutput();if(p.getExitCode()!=0)return false;for(auto line:StringArray::fromLines(s))if(line.trim().startsWithIgnoreCase("1bd0abd2fa6e84bcf441fcc81e5e3a6049cf1c0f99d3da337c79d7d860b41576 "))return true;return false;}
 void publish(const File& base,const String& kind,const String& id){check();if(!base.getChildFile(kind+".active").replaceWithText(id))throw std::runtime_error("Cannot activate new engine");}
 void installVideo(const File&){if(!videoTool().existsAsFile()||!run({videoTool().getFullPathName(),"-version"},15000))throw std::runtime_error("FFmpeg missing - reinstall PALM package");setProgress(20);}
 void installAI(const File& base){auto id=Uuid().toString();auto stage=base.getChildFile("ai-"+id);if(stage.createDirectory().failed())throw std::runtime_error("Cannot create AI engine directory");try{report("AI engine: checking native CPU runtime...");auto exe=assets().getChildFile("ai/ba_stems_native");if(!exe.existsAsFile())throw std::runtime_error("Native CPU engine missing - reinstall PALM package");setProgress(35);auto model=stage.getChildFile("htdemucs.onnx"),old=nativeDir().getChildFile("htdemucs.onnx"),part=base.getChildFile("htdemucs.onnx.part");report("AI engine: checking existing model...");if(hash(old))copy(old,model,35,85);else{if(part.getSize()>modelBytes||(part.getSize()==modelBytes&&!hash(part)))part.deleteFile();if(!hash(part)){auto dl=[&](bool resume){StringArray args={systemTool("curl.exe").getFullPathName(),"--fail","--location","--silent","--connect-timeout","15","--max-time","900","--max-filesize",String(modelBytes),"--proto","=https","--proto-redir","=https"};if(resume){args.add("--continue-at");args.add("-");}args.add("--output");args.add(part.getFullPathName());args.add("https://huggingface.co/Healthykid/htdemucs-onnx/resolve/main/htdemucs_htd_core_L343980_f16w.onnx");return run(args,920000,[&]{setProgress(palm_setup::part(35,80,part.getSize(),modelBytes));report("AI model: "+String(jlimit(0,100,(int)(100*part.getSize()/modelBytes)))+"% downloaded");});};bool resumed=part.getSize()>0;if(!dl(resumed)){check();if(!resumed)throw std::runtime_error("Model download failed - click Install AI to retry");part.deleteFile();if(!dl(false))throw std::runtime_error("Model download failed - click Install AI to retry");}}report("AI model: verifying SHA-256...");if(!hash(part)){part.deleteFile();throw std::runtime_error("Model integrity verification failed");}setProgress(81);copy(part,model,81,85);}check();setProgress(85);report("AI engine: testing low-memory CPU inference...");auto test=stage.getChildFile("smoke");if(test.createDirectory().failed())throw std::runtime_error("Cannot create test directory");auto wav=test.getChildFile("test.wav"),out=test.getChildFile("out"),log=root().getChildFile("Engines-023/install-test.log");auto ff=videoTool();if(!run({ff.getFullPathName(),"-nostdin","-loglevel","error","-y","-f","lavfi","-i","sine=frequency=440:sample_rate=44100:duration=1","-ac","2","-c:a","pcm_f32le",wav.getFullPathName()},30000))throw std::runtime_error("AI engine test audio failed");setProgress(89);if(!run({exe.getFullPathName(),wav.getFullPathName(),out.getFullPathName(),test.getChildFile("progress.txt").getFullPathName(),log.getFullPathName(),model.getFullPathName(),"low"},600000,[&]{auto line=test.getChildFile("progress.txt").loadFileAsString().trim();if(line.isNotEmpty())report("AI self-test: "+line);}))throw std::runtime_error("AI inference test failed - see Engines-023/install-test.log");setProgress(95);AudioFormatManager fm;fm.registerBasicFormats();for(auto n:{"vocals.wav","other.wav","bass.wav","drums.wav"}){std::unique_ptr<AudioFormatReader> r(fm.createReaderFor(out.getChildFile(n)));if(!r||r->lengthInSamples!=44100||r->numChannels!=2||r->sampleRate!=44100)throw std::runtime_error("AI self-test: invalid output stems");}setProgress(98);test.deleteRecursively();if(nativeDir().getChildFile("CPU_ONLY.txt").existsAsFile())stage.getChildFile("CPU_ONLY.txt").create();if(nativeDir().getChildFile("EXTERNAL_ONLY.txt").existsAsFile())stage.getChildFile("EXTERNAL_ONLY.txt").create();publish(base,"ai",id);part.deleteFile();}catch(...){stage.deleteRecursively();throw;}}
 std::atomic<int> progress{0};std::atomic<bool> busy{false},cancelled{false},success{false};std::mutex mu;String status;std::thread worker;
};
}

