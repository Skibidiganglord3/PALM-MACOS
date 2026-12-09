#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include "Core.h"
#include "UILayout.h"
#include "WaveFollow.h"
#include "EngineInstall.h"
#include "BpmTitle.h"
#include <atomic>
#include <mutex>
#include <thread>
#include <optional>
#include <cmath>
#include <algorithm>
#include <stdexcept>
#include <condition_variable>
#include <utility>
#include <memory>
#include <functional>
#include <string_view>
#include <charconv>
#include <chrono>
#include <string>
#if JUCE_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif JUCE_MAC
#include <spawn.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <crt_externs.h>
#include "MacWindow.h"
#endif
using namespace juce;
namespace {
constexpr int previewFps=24;
File toolPath(){return ba_install::videoTool();}
bool ffmpeg(const StringArray& args,int timeout,const std::atomic<bool>* cancel=nullptr){StringArray cmd;auto f=toolPath();cmd.add(f.existsAsFile()?f.getFullPathName():"ffmpeg");cmd.addArray(args);ChildProcess p;if(!p.start(cmd,0))return false;int elapsed=0;while(!p.waitForProcessToFinish(100)){if((cancel&&cancel->load())||(elapsed+=100)>=timeout){p.kill();p.waitForProcessToFinish(2000);return false;}}return p.getExitCode()==0;}
// FFmpeg -progress reports actual output time in microseconds. 100 is reserved for successful completion.
static int videoProgressFromReport(std::string_view report,double duration,int previous){
 if(!std::isfinite(duration)||duration<=0)return previous;
 constexpr std::string_view key="out_time_us=";
 while(!report.empty()){
  auto end=report.find('\n');if(end==std::string_view::npos)break;auto line=report.substr(0,end);report.remove_prefix(end+1);
  if(!line.empty()&&line.back()=='\r')line.remove_suffix(1);
  if(line.substr(0,key.size())!=key)continue;
  auto value=line.substr(key.size());long long us=0;auto result=std::from_chars(value.data(),value.data()+value.size(),us);
  if(result.ec!=std::errc{}||result.ptr!=value.data()+value.size()||us<0)continue;
  double percent=(double)us/(duration*1000000.0)*100.0;
  previous=std::max(previous,(int)std::clamp(percent,0.0,99.0));
 }return previous;
}
static bool ffmpegVideoProgress(StringArray args,const File& report,double duration,const std::atomic<bool>& cancel,std::atomic<int>& progress){
 StringArray cmd;auto f=toolPath();cmd.add(f.existsAsFile()?f.getFullPathName():"ffmpeg");cmd.add("-progress");cmd.add(report.getFullPathName());cmd.add("-nostats");cmd.addArray(args);
 ChildProcess p;if(cancel.load()||!p.start(cmd,0))return false;
 int elapsed=0;while(!p.waitForProcessToFinish(100)){
  if(cancel.load()||(elapsed+=100)>=480000){p.kill();p.waitForProcessToFinish(2000);return false;}
  if(elapsed%500==0&&report.existsAsFile())progress.store(videoProgressFromReport(report.loadFileAsString().toStdString(),duration,progress.load()));
 }return !cancel.load()&&p.getExitCode()==0;
}
File mediaStore(){return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("BASample/Media");}
File stemNative(){
#if JUCE_MAC
 return ba_install::assets().getChildFile("ai/ba_stems_native");
#else
 return ba_install::nativeDir().getChildFile("ba_stems_native.exe");
#endif
}
// Disk-backed planar float PCM; the OS can reclaim unneeded pages.
struct StemDisk {File file;bool temporary=true;std::unique_ptr<MemoryMappedFile> map;~StemDisk(){map.reset();if(temporary)file.deleteFile();}const float* channel(int c,int n)const{return static_cast<const float*>(map->getData())+(int64)c*n;}};
struct Media {File original,folder,persistent,videoFolder;String bpmQuery;int analysisVersion=5;AudioBuffer<float> audio;std::array<std::unique_ptr<StemDisk>,4> stems;int mask=15;ba::StemLevels stemLevels=ba::defaultStemLevels;bool hasStems=false,stemsCached=false;double rate=44100;std::vector<float> overview;std::vector<std::array<float,3>> bands;bool video=false,originalQuality=false;~Media(){for(auto& stem:stems)stem.reset();if(folder.isDirectory())folder.deleteRecursively();}};
static void readStems(Media& target,const File& folder,int mask,int length,const File& scratch){
 std::array<std::unique_ptr<StemDisk>,4> tracks;const char* names[]={"vocals.wav","other.wav","bass.wav","drums.wav"};AudioFormatManager fm;fm.registerBasicFormats();
 constexpr int block=16384;std::vector<float> out(block);
 for(int k=0;k<4;++k){std::unique_ptr<AudioFormatReader> rd(fm.createReaderFor(folder.getChildFile(names[k])));if(!rd||rd->sampleRate<1000||rd->sampleRate>192000||rd->lengthInSamples<2)throw std::runtime_error("Missing or invalid stem WAV");double ratio=rd->sampleRate/target.rate;if(std::abs(rd->lengthInSamples/rd->sampleRate-length/target.rate)>.15)throw std::runtime_error("Stem duration differs from sample");
  auto track=std::make_unique<StemDisk>();auto source=folder.getChildFile(names[k]);auto disk=folder.getChildFile("palm-"+String(k)+"-"+String(length)+"-"+String(target.rate,3)+"-"+String(source.getSize())+"-"+String(source.getLastModificationTime().toMilliseconds())+".raw");const auto bytes=(int64)length*2*sizeof(float);
  if(disk.getSize()==bytes){track->file=disk;track->temporary=false;track->map=std::make_unique<MemoryMappedFile>(disk,MemoryMappedFile::readOnly);if(track->map->getData()&&track->map->getSize()==(size_t)bytes){tracks[k]=std::move(track);continue;}track->map.reset();track->temporary=true;}
  track->file=scratch.getChildFile("pcm-"+Uuid().toString()+".raw");
  {FileOutputStream writer(track->file,65536);if(!writer.openedOk())throw std::runtime_error("Cannot create stem PCM cache");AudioBuffer<float> src(2,(int)std::ceil(block*ratio)+4);
   for(int c=0;c<2;++c)for(int j=0;j<length;j+=block){int count=std::min(block,length-j);int64 first=(int64)std::floor(j*ratio),last=(int64)std::floor((j+count-1)*ratio)+1;int n=(int)std::max<int64>(0,std::min<int64>(rd->lengthInSamples-first,last-first+1));src.clear();if(n>0&&!rd->read(&src,0,n,first,true,true))throw std::runtime_error("Stem decode failed");auto* in=src.getReadPointer(rd->numChannels==1?0:c);for(int i=0;i<count;++i){double pos=(j+i)*ratio-first;int at=(int)pos;out[i]=at>=n?0.f:in[at]+(in[std::min(at+1,n-1)]-in[at])*(float)(pos-at);if(!std::isfinite(out[i]))throw std::runtime_error("Invalid stem sample");}if(!writer.write(out.data(),(size_t)count*sizeof(float)))throw std::runtime_error("Stem PCM write failed");}
   writer.flush();if(writer.getStatus().failed())throw std::runtime_error("Stem PCM flush failed");}
  // Keep a reusable PCM cache only beside persistent stem WAVs. Never replace a mapped file.
  if(folder.isAChildOf(mediaStore())&&!disk.exists()){auto staged=disk.getSiblingFile("pcm-stage-"+Uuid().toString()+".tmp");if(track->file.copyFileTo(staged)&&staged.getSize()==bytes&&!disk.exists()&&staged.moveFileTo(disk)){track->file.deleteFile();track->file=disk;track->temporary=false;}staged.deleteFile();}
  track->map=std::make_unique<MemoryMappedFile>(track->file,MemoryMappedFile::readOnly);if(!track->map->getData()||track->map->getSize()!=(size_t)length*2*sizeof(float))throw std::runtime_error("Stem PCM mapping failed");tracks[k]=std::move(track);
 }target.stems=std::move(tracks);target.mask=mask&15;target.hasStems=true;
}
static String cleanBpmTitle(const String& value){return String::fromUTF8(ba::bpmTitle(value.toStdString()).c_str());}
static String embeddedBpmTitle(const AudioFormatReader* rd){if(!rd)return {};String title,artist;for(const auto& key:rd->metadataValues.getAllKeys()){auto k=key.toLowerCase();auto v=rd->metadataValues.getValue(key,String());if(k=="title"||k=="inam"||k=="tit2")title=cleanBpmTitle(v);else if(k=="artist"||k=="iart"||k=="tpe1")artist=cleanBpmTitle(v);}return title.isNotEmpty()?(artist.isNotEmpty()?artist+" - "+title:title):String();}
static bool writeFloatWav(const File& path,const AudioBuffer<float>& audio,double rate,const std::function<void()>& check={}){
 if(rate<1000||rate>192000)return false;FileOutputStream stream(path,65536);if(!stream.openedOk())return false;const int length=audio.getNumSamples(),sr=(int)std::round(rate);auto u32=[&](int v){return stream.writeInt(v);};auto u16=[&](short v){return stream.writeShort(v);};if(!stream.write("RIFF",4)||!u32(48+length*8)||!stream.write("WAVEfmt ",8)||!u32(16)||!u16(3)||!u16(2)||!u32(sr)||!u32(sr*8)||!u16(8)||!u16(32)||!stream.write("fact",4)||!u32(4)||!u32(length)||!stream.write("data",4)||!u32(length*8))return false;std::vector<float> interleaved(32768);auto* l=audio.getReadPointer(0);auto* r=audio.getReadPointer(1);for(int j=0;j<length;j+=16384){if(check)check();int n=std::min(16384,length-j);for(int i=0;i<n;++i){interleaved[2*i]=l[j+i];interleaved[2*i+1]=r[j+i];}if(!stream.write(interleaved.data(),n*8))return false;}stream.flush();return stream.getStatus().wasOk();}
static ba::Analysis analyseAudio(const AudioBuffer<float>& audio,double rate,int version){bool modern=version>=2;int length=audio.getNumSamples(),stride=std::max(1,(int)(rate/12000));std::vector<float> mono;mono.reserve((length+stride-1)/stride);auto* l=audio.getReadPointer(0);auto* r=audio.getReadPointer(1);bool single=false;if(modern){double mid=0,side=0;for(int i=0;i<length;i+=16){double x=l[i]+r[i],y=l[i]-r[i];mid+=x*x;side+=y*y;}single=side>8*std::max(1e-12,mid);}for(int i=0;i<length;i+=stride){float sum=0;int end=std::min(length,i+stride);for(int j=i;j<end;++j)sum+=single?l[j]:(l[j]+r[j])*.5f;mono.push_back(sum/(end-i));}auto a=ba::analyse(mono,rate/stride,modern,version>=3,version>=4,version>=5);a.duration=length/rate;return a;}
static File cacheFor(const Media& m,bool modern){if(!m.persistent.existsAsFile())return {};return m.persistent.getSiblingFile("PalmCache-026-"+String(m.persistent.getSize())+"-"+String(m.persistent.getLastModificationTime().toMilliseconds())+(modern?"-new":"-legacy"));}
static bool readAnalysis(const File& file,Media& m,ba::Analysis& a,double duration){
 if(!file.existsAsFile()||file.getSize()>8*1024*1024)return false;auto x=XmlDocument::parse(file);if(!x||!x->hasTagName("PalmAnalysis026")||std::abs(x->getDoubleAttribute("duration")-duration)>.00001||x->getDoubleAttribute("rate")!=m.rate)return false;
 ba::Analysis next;next.duration=duration;next.bpm=x->getDoubleAttribute("bpm");next.phase=x->getDoubleAttribute("phase");next.confidence=x->getDoubleAttribute("confidence");next.leadIn=x->getDoubleAttribute("lead");if(!std::isfinite(next.bpm)||next.bpm<20||next.bpm>400||!std::isfinite(next.phase)||!std::isfinite(next.confidence)||!std::isfinite(next.leadIn))return false;
 std::vector<float> overview;std::vector<std::array<float,3>> bands;for(auto* e:x->getChildIterator()){if(e->hasTagName("p")){ba::Peak p{e->getDoubleAttribute("t"),e->getDoubleAttribute("s"),e->getDoubleAttribute("l"),e->getDoubleAttribute("m"),e->getDoubleAttribute("h")};if(!std::isfinite(p.time)||!std::isfinite(p.strength)||!std::isfinite(p.low)||!std::isfinite(p.mid)||!std::isfinite(p.high)||p.time<0||p.time>duration+.1||(!next.peaks.empty()&&p.time<next.peaks.back().time))return false;next.peaks.push_back(p);}else if(e->hasTagName("b")){double t=e->getDoubleAttribute("t");if(!std::isfinite(t)||(!next.beats.empty()&&t<=next.beats.back()))return false;next.beats.push_back(t);}else if(e->hasTagName("w")){float v=(float)e->getDoubleAttribute("p");std::array<float,3> b{{(float)e->getDoubleAttribute("l"),(float)e->getDoubleAttribute("m"),(float)e->getDoubleAttribute("h")}};if(!std::isfinite(v)||!std::isfinite(b[0])||!std::isfinite(b[1])||!std::isfinite(b[2]))return false;overview.push_back(v);bands.push_back(b);}}
 if(overview.size()!=1200||next.peaks.size()>15000||next.beats.size()>3000)return false;m.overview=std::move(overview);m.bands=std::move(bands);a=std::move(next);return true;
}
static void writeAnalysis(const File& file,const Media& m,const ba::Analysis& a){XmlElement x("PalmAnalysis026");x.setAttribute("duration",a.duration);x.setAttribute("rate",m.rate);x.setAttribute("bpm",a.bpm);x.setAttribute("phase",a.phase);x.setAttribute("confidence",a.confidence);x.setAttribute("lead",a.leadIn);for(auto p:a.peaks){auto* e=x.createNewChildElement("p");e->setAttribute("t",p.time);e->setAttribute("s",p.strength);e->setAttribute("l",p.low);e->setAttribute("m",p.mid);e->setAttribute("h",p.high);}for(auto t:a.beats)x.createNewChildElement("b")->setAttribute("t",t);for(size_t i=0;i<m.overview.size();++i){auto* e=x.createNewChildElement("w");e->setAttribute("p",(double)m.overview[i]);e->setAttribute("l",(double)m.bands[i][0]);e->setAttribute("m",(double)m.bands[i][1]);e->setAttribute("h",(double)m.bands[i][2]);}auto tmp=file.getSiblingFile("analysis-"+Uuid().toString()+".tmp");if(x.writeTo(tmp))tmp.moveFileTo(file);tmp.deleteFile();}
static bool stemFiles(const File& dir){for(auto name:{"vocals.wav","other.wav","bass.wav","drums.wav"})if(!dir.getChildFile(name).existsAsFile())return false;return true;}
struct Snapshot {ba::State state;std::vector<double> beats;double leadIn=0;std::vector<float> overview;std::vector<std::array<float,3>> bands;String filename,status,bpmQuery;double duration=0,confidence=0;File folder,identity;bool video=false,originalQuality=false,undo=false,redo=false,busy=false,stemBusy=false,hasStems=false;int mask=15;ba::StemLevels stemLevels=ba::defaultStemLevels;};
class DetachedVideo;
struct PlaybackDisplay { int pad=-1; double origin=-1, position=-1; bool active=false; };
struct VideoFeed {std::atomic<double> position{-1};std::atomic<bool> alive{true};File folder;bool video=false;};
class Processor final:public AudioProcessor,private Timer {
public:
 Processor():AudioProcessor(BusesProperties().withOutput("Output",AudioChannelSet::stereo(),true)){startTimerHz(5);}
 ~Processor() override{closing=true;stopTimer();shutdownDetached();videoCancel=true;engines.cancel();if(worker.joinable())worker.join();videoCancel=true;if(videoWorker.joinable())videoWorker.join();if(stemWorker.joinable())stemWorker.join();}
 const String getName() const override{return "PALM SAMPLING ENGINE";} bool acceptsMidi()const override{return true;} bool producesMidi()const override{return false;} bool isMidiEffect()const override{return false;} double getTailLengthSeconds()const override{return 0.01;}
 int getNumPrograms()override{return 1;} int getCurrentProgram()override{return 0;}void setCurrentProgram(int)override{}const String getProgramName(int)override{return "Default";}void changeProgramName(int,const String&)override{}
 bool isBusesLayoutSupported(const BusesLayout& l)const override{return l.getMainOutputChannelSet()==AudioChannelSet::stereo()||l.getMainOutputChannelSet()==AudioChannelSet::mono();}
 void prepareToPlay(double sr,int)override{std::lock_guard<std::mutex> g(mu);outRate=sr;player.reset();player.resetStemMix();}void releaseResources()override{}
 void processBlock(AudioBuffer<float>& b,MidiBuffer& midi)override{
  ScopedNoDenormals no; b.clear();if(auto* ph=getPlayHead())if(auto p=ph->getPosition()){if(auto bpm=p->getBpm())hostBpm.store(*bpm); if(wasPlaying&&!p->getIsPlaying())stopRequested.store(true);wasPlaying=p->getIsPlaying();hostTransportRunning.store(wasPlaying);}
  std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g||!media)return;auto& m=*media;auto& source=m.audio;ba::StemMix mix;mix.mask=m.mask;mix.levels=m.stemLevels;if(m.hasStems)for(int k=0;k<4;++k){mix.left[k]=m.stems[k]->channel(0,source.getNumSamples());mix.right[k]=m.stems[k]->channel(1,source.getNumSamples());}auto& s=session.state();if(stopRequested.exchange(false))player.stopAll();
  int pv=preview.exchange(-1);bool midiStart=false;for(const auto event:midi)if(event.getMessage().isNoteOn()){midiStart=true;break;}
  sourceTransport.handleMidi(midiStart,pv>=0);
  if(sourceTransport.engaged){player.stopAll();sourceTransport.render(source.getReadPointer(0),source.getReadPointer(1),source.getNumSamples(),m.rate,outRate,b.getWritePointer(0),b.getNumChannels()>1?b.getWritePointer(1):nullptr,b.getNumSamples());sourcePlaying.store(sourceTransport.playing);playPos.store(sourceTransport.seconds);videoFeed->position.store(sourceTransport.seconds,std::memory_order_relaxed);publishPlayback({});return;}
  sourcePlaying.store(false);
  auto trigger=[&](int note,float v,int explicitPad=-1){int index=explicitPad>=0?explicitPad:s.bank*128+note;if(index>=0&&index<(int)s.chops.size()){double speed=s.sync?std::clamp(hostBpm.load()/s.bpm,.125,8.):1.;auto chop=s.chops[index];chop.pitch=ba::effectivePitch(s,chop);const auto* map=s.sync&&s.adaptive?&session.analysis().beats:nullptr;if(chop.end>chop.start){player.trigger(note,v,chop,m.rate,outRate,speed,source.getNumSamples()/m.rate,s.playback,s.mono,true,map,hostBpm.load());audioPad=index;}}};
  if(pv>=0)trigger(pv%128,1,pv);int at=0;auto render=[&](int end){if(end<=at)return;player.render(source.getReadPointer(0),source.getReadPointer(1),source.getNumSamples(),b.getWritePointer(0,at),b.getNumChannels()>1?b.getWritePointer(1,at):nullptr,end-at,m.hasStems?&mix:nullptr,std::max(1,(int)std::round(outRate*.01)));at=end;};
  for(const auto meta:midi){int offset=jlimit(0,b.getNumSamples(),meta.samplePosition);render(offset);auto msg=meta.getMessage();if(msg.isNoteOn())trigger(msg.getNoteNumber(),msg.getFloatVelocity());else if(msg.isNoteOff())player.off(msg.getNoteNumber());else if(msg.isAllNotesOff()||msg.isAllSoundOff())player.stopAll();}render(b.getNumSamples());const double position=player.positionSeconds(m.rate);playPos.store(position);videoFeed->position.store(position,std::memory_order_relaxed);auto trace=player.playbackTrace(m.rate);publishPlayback({trace.position>=0?audioPad:-1,trace.origin,trace.position,trace.active});
 }
 void toggleSource(){std::lock_guard<std::mutex> g(mu);if(!media||!ba::sourceControlsReady(media->audio.getNumSamples()/media->rate,busy.load()))return;sourceTransport.toggle(media->audio.getNumSamples()/media->rate);sourcePlaying.store(sourceTransport.playing);}
 void seekSource(double t){std::lock_guard<std::mutex> g(mu);if(!media||!ba::sourceControlsReady(media->audio.getNumSamples()/media->rate,busy.load()))return;const bool midiActive=!sourceTransport.engaged&&player.playbackTrace(media->rate).active;sourceTransport.seek(t,media->audio.getNumSamples()/media->rate);if(midiActive){sourceTransport.engaged=false;return;}playPos.store(sourceTransport.seconds);videoFeed->position.store(sourceTransport.seconds);}
 void restartSource(){seekSource(0);}
 bool hasEditor()const override{return true;} AudioProcessorEditor* createEditor()override;
 template<class F> void edit(F f){if(busy.load())return;std::lock_guard<std::mutex> g(mu);if(!media)return;f(session);++revision;}
 void editPitch(int pad,double semitones,bool global){if(busy.load())return;std::lock_guard<std::mutex> g(mu);if(!media)return;if(global)session.setGlobalPitch(semitones);else session.setPitch(pad,semitones);++revision;}
 void generate(ba::Mode mode,int n,double step,double variation){if(busy.exchange(true))return;if(worker.joinable())worker.join();ba::Session copy;int rev;{std::lock_guard<std::mutex> g(mu);if(!media){busy=false;return;}copy=session;rev=revision;if(!stemBusy.load())stemStatus.clear();status="Analyse des points...";}worker=std::thread([this,copy=std::move(copy),rev,mode,n,step,variation]()mutable{try{auto r=copy.generate(mode,n,step,variation);std::lock_guard<std::mutex> g(mu);if(revision==rev){session=std::move(copy);++revision;player.reset();status=String(r.message)+" / "+String(r.changed)+" changed";}}catch(...){std::lock_guard<std::mutex> g(mu);status="Auto Cut failed";}busy=false;});}
 void reanalyseTempo(){if(busy.exchange(true))return;if(worker.joinable())worker.join();std::shared_ptr<Media> target;ba::State saved;{std::lock_guard<std::mutex> g(mu);target=media;if(!target){busy=false;return;}saved=session.state();status="Reanalysing BPM (keeping chops)...";if(!stemBusy.load())stemStatus.clear();}worker=std::thread([this,target,saved=std::move(saved)]()mutable{try{auto a=analyseAudio(target->audio,target->rate,5);if(a.confidence<.08)throw std::runtime_error("Tempo uncertain: original grid preserved");auto cache=cacheFor(*target,true);if(cache!=File()&&cache.createDirectory().wasOk())writeAnalysis(cache.getChildFile("analysis-v5.xml"),*target,a);ba::Session next;next.reset(a);saved.bpm=a.bpm;saved.phase=a.phase;saved.adaptive=a.beats.size()>1;next.restore(saved);{std::lock_guard<std::mutex> g(mu);if(media==target){session=std::move(next);target->analysisVersion=5;player.reset();++revision;status=a.beats.size()>1?"Live grid rebuilt / cuts kept":"Fixed BPM rebuilt / cuts kept";}}}catch(const std::exception& e){std::lock_guard<std::mutex> g(mu);status=String(e.what());}catch(...){std::lock_guard<std::mutex> g(mu);status="Tempo analysis failed";}busy=false;});}
 bool applyReference(double bpm,const File& expected){
  if(!std::isfinite(bpm)||bpm<40||bpm>240||busy.load())return false;
  std::lock_guard<std::mutex> g(mu);
  if(busy.load()||!media||expected==File()||media->folder!=expected)return false;
  if(std::abs(session.state().bpm-bpm)>1e-9||session.state().adaptive)session.setTempo(bpm);
  status="Reference BPM applied: "+String(bpm,2)+" / existing chops kept";++revision;return true;
 }
 bool isImportBusy() const {return busy.load();}
 void load(File file,std::optional<ba::State> saved={},bool originalQuality=true,int savedMask=15,bool restoreStems=false,ba::StemLevels savedLevels=ba::defaultStemLevels,int analysisVersion=5){
  if(!saved&&!busy.load()){std::lock_guard<std::mutex> g(mu);pendingRestore.reset();}
  if(saved&&file.existsAsFile()&&file.hasFileExtension("mp4;mov;mkv;avi;webm;m4v;m4a")&&!ba_install::videoTool().existsAsFile()){std::lock_guard<std::mutex> g(mu);pendingRestore=Pending{file,*saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion};status="Install video engine to restore saved sample";++revision;return;}
  if(busy.exchange(true)){if(saved){std::lock_guard<std::mutex> g(mu);pendingRestore=Pending{file,*saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion};}return;}if(worker.joinable())worker.join();{std::lock_guard<std::mutex> g(mu);if(!stemBusy.load())stemStatus.clear();status="Import / analysis...";}
  worker=std::thread([this,file,saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion]{try{
    videoCancel=true;if(videoWorker.joinable())videoWorker.join();if(closing.load()){busy=false;return;}videoCancel=false;videoCacheProgress.store(-1);
    if(!file.existsAsFile())throw std::runtime_error("Source file missing");auto m=std::make_shared<Media>();m->original=file;m->analysisVersion=analysisVersion;m->mask=savedMask&15;m->stemLevels=savedLevels;auto store=mediaStore();if(file.isAChildOf(store)){m->persistent=file;}else{auto dir=store.getChildFile(Uuid().toString());if(dir.createDirectory().wasOk()){auto dst=dir.getChildFile(file.getFileName());if(file.copyFileTo(dst)&&dst.getSize()==file.getSize())m->persistent=dst;}}auto root=File::getSpecialLocation(File::tempDirectory).getChildFile("BASample");root.createDirectory();m->folder=root.getChildFile(Uuid().toString());if(m->folder.createDirectory().failed())throw std::runtime_error("Cannot create cache");
    auto cache=cacheFor(*m,analysisVersion>=2);if(cache!=File()&&cache.createDirectory().failed())cache=File();AudioFormatManager fm;fm.registerBasicFormats();std::unique_ptr<AudioFormatReader> rd(fm.createReaderFor(file));bool video=file.hasFileExtension("mp4;mov;mkv;avi;webm;m4v");
    m->bpmQuery=embeddedBpmTitle(rd.get());if(saved){std::lock_guard<std::mutex> g(mu);if(lastRestoredState){auto title=cleanBpmTitle(lastRestoredState->getStringAttribute("bpmQuery"));if(title.isNotEmpty())m->bpmQuery=title;}}if(file.isAChildOf(store)&&file.getParentDirectory().getFileName().startsWith("youtube-")){auto t=file.getSiblingFile("title.txt");if(t.existsAsFile()&&t.getSize()<16384){auto title=cleanBpmTitle(t.loadFileAsString());if(title.isNotEmpty())m->bpmQuery=title;}}
    const bool onlineCompact=file.isAChildOf(store)&&file.getParentDirectory().getFileName().startsWith("youtube-")&&file.getFileName().startsWith("compact-1080-")&&file.hasFileExtension("mp4");
    auto decodedCache=cache!=File()?cache.getChildFile("audio.wav"):File();if(!video&&decodedCache.existsAsFile()){if(auto* cachedReader=fm.createReaderFor(decodedCache))rd.reset(cachedReader);}
    if(video||!rd){auto wav=m->folder.getChildFile("audio.wav");auto cached=cache!=File()?cache.getChildFile("audio.wav"):File();if(cached.existsAsFile())rd.reset(fm.createReaderFor(cached));if(!cached.existsAsFile()||!rd||rd->lengthInSamples<2){if(!ffmpeg({"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",file.getFullPathName(),"-map","0:a:0","-vn","-ac","2","-ar","44100","-t","300","-c:a","pcm_s16le",wav.getFullPathName()},120000))throw std::runtime_error("FFmpeg import failed - ENGINES / Install video engine, then reopen");rd.reset(fm.createReaderFor(wav));if(rd&&!onlineCompact&&cached!=File()&&!cached.exists()){auto stage=cache.getChildFile("audio-"+Uuid().toString()+".tmp");if(wav.copyFileTo(stage)&&stage.getSize()==wav.getSize()&&!cached.exists())stage.moveFileTo(cached);stage.deleteFile();}}}
    if(m->bpmQuery.isEmpty())m->bpmQuery=embeddedBpmTitle(rd.get());if(m->bpmQuery.isEmpty())m->bpmQuery=cleanBpmTitle(file.getFileNameWithoutExtension());
    if(!rd||rd->sampleRate<1000||rd->sampleRate>192000||rd->lengthInSamples<2)throw std::runtime_error("Unsupported or empty audio");m->rate=rd->sampleRate;int length=(int)std::min<int64>(rd->lengthInSamples,(int64)(m->rate*300));m->audio.setSize(2,length);if(!rd->read(&m->audio,0,length,0,true,true))throw std::runtime_error("Audio decode failed");if(rd->numChannels==1)m->audio.copyFrom(1,0,m->audio,0,0,length);if(!video&&cache!=File()&&!file.hasFileExtension("wav;aiff;aif")&&!decodedCache.exists()){auto tmp=cache.getChildFile("decoded-"+Uuid().toString()+".wav");if(writeFloatWav(tmp,m->audio,m->rate)&&!decodedCache.exists())tmp.moveFileTo(decodedCache);tmp.deleteFile();}
    if(onlineCompact){rd.reset();m->folder.getChildFile("audio.wav").deleteFile();}
    // Analysis at ~12 kHz. Downsample by averaging; never on the audio callback.
    const char* analysisName=analysisVersion>=5?"analysis-v5.xml":analysisVersion>=4?"analysis-v4.xml":analysisVersion>=3?"analysis-v3.xml":"analysis.xml";ba::Analysis a;bool analysisHit=cache!=File()&&readAnalysis(cache.getChildFile(analysisName),*m,a,length/m->rate);if(!analysisHit){a=analyseAudio(m->audio,m->rate,analysisVersion);auto* l=m->audio.getReadPointer(0);auto* r=m->audio.getReadPointer(1);
    m->overview.resize(1200);m->bands.resize(1200);float low=0,mid=0;float lowA=1-std::exp(-2*3.14159265*180/m->rate),midA=1-std::exp(-2*3.14159265*2200/m->rate);for(int i=0;i<1200;++i){int begin=(int)((int64)i*length/1200),end=(int)((int64)(i+1)*length/1200);float peak=0;for(int j=begin;j<end;++j){peak=std::max(peak,std::max(std::abs(l[j]),std::abs(r[j])));float x=(l[j]+r[j])*.5f;low+=lowA*(x-low);mid+=midA*(x-mid);m->bands[i][0]+=low*low;m->bands[i][1]+=(mid-low)*(mid-low);m->bands[i][2]+=(x-mid)*(x-mid);}m->overview[i]=peak;}if(cache!=File())writeAnalysis(cache.getChildFile(analysisName),*m,a);}
    m->originalQuality=originalQuality&&!onlineCompact;auto videoCache=!onlineCompact&&cache!=File()?cache.getChildFile(originalQuality?"video-hq":"video-light"):File();if(video&&videoCache!=File()&&videoCache.getChildFile("complete.txt").existsAsFile()&&videoCache.getChildFile("frame_000000.jpg").existsAsFile()){m->video=true;m->videoFolder=videoCache;}
    bool stemsMissing=false;if(restoreStems){try{if(!m->persistent.existsAsFile())throw std::runtime_error("No saved media");readStems(*m,m->persistent.getSiblingFile("stems"),savedMask,m->audio.getNumSamples(),m->folder);m->stemsCached=true;}catch(...){m->hasStems=false;stemsMissing=true;}}ba::Session next;next.reset(a);if(saved){auto restored=*saved;for(auto& c:restored.chops)c.locked=false;next.restore(std::move(restored));}else next.generate(ba::Mode::Find,32,1.);
    std::shared_ptr<Media> old;{std::lock_guard<std::mutex> g(mu);old=std::move(media);media=m;stemStatus.clear();session=std::move(next);lastRestoredState.reset();++revision;player.reset();player.resetStemMix();sourceTransport.clear();sourcePlaying=false;audioPad=-1;publishPlayback({});playPos=-1;videoFeed->position.store(-1,std::memory_order_relaxed);status=video&&!media->video?"Audio ready / preparing video cache":(a.confidence<.15?"Tempo uncertain: correct manually":(media->originalQuality?"Ready / original-size HQ preview 24 fps":"Ready / light preview 24 fps"));if(stemsMissing)status="Audio ready / saved stems unavailable";else if(!media->persistent.existsAsFile())status="Ready / media backup failed: keep original";}old.reset();
    if(video&&!m->video&&!closing.load()){videoCacheProgress.store(0);videoWorker=std::thread([this,m,file,originalQuality,videoCache,onlineCompact]{try{
      auto frames=m->folder.getChildFile("video");frames.createDirectory();StringArray args={"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",file.getFullPathName(),"-map","0:v:0","-an","-filter_threads","1","-vf",onlineCompact?"fps=24,scale=w='min(1280,iw)':h='min(720,ih)':force_original_aspect_ratio=decrease:force_divisible_by=2":originalQuality?"fps=24":"fps=24,scale=w='min(960,iw)':h=-2","-t","300","-c:v","mjpeg","-threads","1","-q:v",onlineCompact?"8":originalQuality?"2":"5","-start_number","0",frames.getChildFile("frame_%06d.jpg").getFullPathName()};auto report=m->folder.getChildFile("video-progress.txt");bool ok=ffmpegVideoProgress(args,report,m->audio.getNumSamples()/m->rate,videoCancel,videoCacheProgress)&&frames.getChildFile("frame_000000.jpg").existsAsFile();report.deleteFile();if(ok&&videoCache!=File()&&!videoCache.exists()&&frames.getChildFile("complete.txt").replaceWithText("OK")&&frames.moveFileTo(videoCache))frames=videoCache;
      {std::lock_guard<std::mutex> g(mu);if(media==m&&!videoCancel.load()){m->video=ok;m->videoFolder=frames;status=ok?"Ready / video cache available (100%)":"Audio ready / video proxy unavailable";videoCacheProgress.store(ok?100:-1);}}
    }catch(...){std::lock_guard<std::mutex> g(mu);if(media==m&&!videoCancel.load()){status="Audio ready / video cache failed";videoCacheProgress.store(-1);}}});}
   }catch(const std::exception&e){std::lock_guard<std::mutex> g(mu);status=String(e.what());}catch(...){std::lock_guard<std::mutex> g(mu);status="Unknown import error";}if(videoCacheProgress.load()>=0&&!videoWorker.joinable())videoCacheProgress.store(-1);busy=false;});
 }
 // Processor timer handles state restoration even with the editor closed.
 ba_install::Installer engines;
 void cancelStems(){stemCancel=true;}
 void importStems(File folder,bool automatic=false){
  if(busy.load()||stemBusy.exchange(true))return;
  if(stemWorker.joinable())stemWorker.join();
  stemCancel=false;
  std::shared_ptr<Media> target;{std::lock_guard<std::mutex> g(mu);target=media;if(!target){stemBusy=false;return;}stemStatus=automatic?"AI stems: starting...":"Loading separated WAV stems...";}
  stemWorker=std::thread([this,target,folder,automatic]() mutable {
#if JUCE_WINDOWS
   SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
#endif
   auto report=[&](const String& msg){std::lock_guard<std::mutex> g(mu);if(media==target)stemStatus=msg;};
   auto checkCancel=[&](){if(closing.load()||stemCancel.load())throw std::runtime_error("Stem analysis cancelled");};
   try{
    struct JobCleanup {File dir;~JobCleanup(){if(dir.isDirectory())dir.deleteRecursively();}} cleanup;
    auto cache=target->persistent.existsAsFile()?target->persistent.getSiblingFile("stems"):File();
    Media prepared;prepared.rate=target->rate;int length=target->audio.getNumSamples();bool loaded=false,cached=false;
    if(automatic&&cache!=File()&&stemFiles(cache)){try{readStems(prepared,cache,15,length,target->folder);loaded=true;cached=true;report("AI stems: cached tracks loaded");}catch(...){report("AI stems: invalid cache, regenerating");}}
    if(!loaded){
     if(automatic){checkCancel();InterProcessLock aiLock("PALM.AI.Extraction.026");if(!aiLock.enter(0))throw std::runtime_error("Another PALM instance is extracting stems");struct Unlock{InterProcessLock& lock;~Unlock(){lock.exit();}} unlock{aiLock};auto exe=stemNative();auto native=ba_install::nativeDir();auto tools=ba_install::root().getChildFile("tools");tools.createDirectory();auto model=native.getChildFile("htdemucs.onnx");if(!exe.existsAsFile()||!model.existsAsFile())throw std::runtime_error("Click INSTALL AI in the plugin");
      auto job=target->folder.getChildFile("stem-job-"+Uuid().toString());cleanup.dir=job;if(job.createDirectory().failed())throw std::runtime_error("Cannot create stem work directory");
      auto wav=job.getChildFile("stem_input.wav");auto out=job.getChildFile("separated");auto progress=job.getChildFile("progress.txt");auto log=tools.getChildFile("stem-"+Uuid().toString()+".log");
      report("AI stems: preparing audio...");
      if(target->rate==44100){if(!writeFloatWav(wav,target->audio,target->rate,checkCancel))throw std::runtime_error("Cannot prepare stem WAV");}else if(!ffmpeg({"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",(target->persistent.existsAsFile()?target->persistent:target->original).getFullPathName(),"-map","0:a:0","-vn","-ac","2","-ar","44100","-t","300","-c:a","pcm_f32le",wav.getFullPathName()},120000,&stemCancel))throw std::runtime_error("Stem audio decode failed (FFmpeg)");
      checkCancel();auto runNative=[&](bool gpu){
#if JUCE_WINDOWS
       if(!native.getChildFile("EXTERNAL_ONLY.txt").existsAsFile()){auto internal=[&]()->std::optional<bool>{
        auto dll=ba_install::assets().getChildFile("ai/palm_stems.dll");
        if(!dll.existsAsFile())return {};
        auto handle=LoadLibraryExW(dll.getFullPathName().toWideCharPointer(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if(!handle)return {};
        struct Close {HMODULE h;~Close(){FreeLibrary(h);}} close{handle};
        using Callback=int(*)(void*,const char*);using Run=int(*)(const wchar_t*,const wchar_t*,const wchar_t*,const wchar_t*,const wchar_t*,int,Callback,void*);
        auto run=reinterpret_cast<Run>(GetProcAddress(handle,"palmSeparate"));if(!run)return {};
        struct Context{Processor* owner;std::function<void(const String&)> notify;};Context ctx{this,report};
        auto cb=+[](void* raw,const char* text)->int{auto& c=*static_cast<Context*>(raw);if(c.owner->closing.load()||c.owner->stemCancel.load())return 0;try{c.notify("PALM AI: "+String::fromUTF8(text));return 1;}catch(...){return 0;}};
        report(gpu?"PALM AI: internal GPU":"PALM AI: internal CPU");
        int result=run(wav.getFullPathName().toWideCharPointer(),out.getFullPathName().toWideCharPointer(),progress.getFullPathName().toWideCharPointer(),log.getFullPathName().toWideCharPointer(),model.getFullPathName().toWideCharPointer(),gpu?1:0,cb,&ctx);checkCancel();return result==0;};if(auto result=internal())return *result;report("Internal engine unavailable - isolated fallback");
       }
#endif
       // Optional process isolation for unstable graphics drivers.
       auto fastExe=exe;
#if JUCE_WINDOWS
       auto bundled=ba_install::assets().getChildFile("ai/ba_stems_native.exe");if(bundled.existsAsFile())fastExe=bundled;
#endif
       ChildProcess child;StringArray cmd={fastExe.getFullPathName(),wav.getFullPathName(),out.getFullPathName(),progress.getFullPathName(),log.getFullPathName(),model.getFullPathName(),gpu?"gpu":"cpu"};if(!child.start(cmd,0))throw std::runtime_error("Cannot start isolated stem engine");int ticks=0;String last;while(!child.waitForProcessToFinish(250)){if(closing.load()||stemCancel.load()||++ticks>7200){child.kill();child.waitForProcessToFinish(2000);throw std::runtime_error("Stem analysis cancelled / timed out");}if(ticks%4==0){auto text=progress.loadFileAsString().trim();if(text.isNotEmpty()&&text!=last){last=text;report("AI stems: "+text);}}}return child.getExitCode()==0;};
      bool gpu=false;
#if JUCE_WINDOWS
      gpu=!native.getChildFile("CPU_ONLY.txt").existsAsFile();
#endif
      bool ok=runNative(gpu);if(!ok&&gpu){checkCancel();report("AI stems: GPU failed, retrying CPU...");ok=runNative(false);}if(!ok)throw std::runtime_error("Native stems failed: open latest stem log");folder=out;
     }
     checkCancel();report("AI stems: verifying four tracks...");if(!stemFiles(folder))throw std::runtime_error("Missing separated WAV stems: open latest stem log");readStems(prepared,folder,15,length,target->folder);
     if(cache!=File()){
      auto staged=cache.getSiblingFile("stems-stage-"+Uuid().toString());bool ok=staged.createDirectory().wasOk();
      if(ok)for(auto name:{"vocals.wav","other.wav","bass.wav","drums.wav"}){auto src=folder.getChildFile(name),dst=staged.getChildFile(name);if(!src.copyFileTo(dst)||dst.getSize()!=src.getSize()){ok=false;break;}}
      if(ok){if(cache.exists()){auto previous=cache.getSiblingFile("stems-previous-"+Uuid().toString());ok=cache.moveFileTo(previous);if(ok){cached=staged.moveFileTo(cache);if(!cached)previous.moveFileTo(cache);}}else cached=staged.moveFileTo(cache);}
      if(staged.isDirectory())staged.deleteRecursively();
     }
    }
    checkCancel();auto tracks=std::move(prepared.stems);std::array<std::unique_ptr<StemDisk>,4> old;
    {std::lock_guard<std::mutex> g(mu);if(media==target){old=std::move(target->stems);target->stems=std::move(tracks);target->hasStems=true;target->stemsCached=cached;stemStatus=cached?"4 stems ready - click to mute, Shift-click to solo":"4 stems ready - cache unavailable, keep source";}}
   }catch(const std::exception&e){report(String(e.what()));}catch(...){report("Stem import failed - open latest stem log");}
   stemBusy=false;
  });
 }
 void toggleStem(int index,bool solo=false){if(index<0||index>3)return;std::lock_guard<std::mutex> g(mu);if(!media||!media->hasStems)return;media->mask=solo?(media->mask==(1<<index)?15:1<<index):(media->mask^(1<<index));}
 void setStemLevel(int index,float gain){if(index<0||index>3)return;std::lock_guard<std::mutex> g(mu);if(media&&media->hasStems)media->stemLevels[index]=ba::sanitizeStemLevel(gain);}
 void servicePending(){if(busy.load())return;std::optional<Pending> p;{std::lock_guard<std::mutex> g(mu);if(pendingRestore&&pendingRestore->file.hasFileExtension("mp4;mov;mkv;avi;webm;m4v;m4a")&&!ba_install::videoTool().existsAsFile())return;p=std::move(pendingRestore);pendingRestore.reset();}if(p)load(p->file,p->state,p->quality,p->mask,p->stems,p->levels,p->modern);}
 bool refreshSnapshot(Snapshot& x,int& lastRevision){std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g)return false;bool active=busy.load(),stemsActive=stemBusy.load();auto visibleStatus=stemStatus.isNotEmpty()?stemStatus:status;if(lastRevision==revision&&x.status==visibleStatus&&x.busy==active&&x.stemBusy==stemsActive&&(!media||x.video==media->video)&&(!media||(x.mask==media->mask&&x.hasStems==media->hasStems&&x.stemLevels==media->stemLevels)))return false;Snapshot next;next.status=visibleStatus;next.busy=active;next.stemBusy=stemsActive;next.state=session.state();next.undo=session.canUndo();next.redo=session.canRedo();if(media){next.filename=media->original.getFileName();next.bpmQuery=media->bpmQuery;next.overview=media->overview;next.bands=media->bands;next.duration=session.analysis().duration;next.confidence=session.analysis().confidence;next.beats=session.analysis().beats;next.leadIn=session.analysis().leadIn;next.video=media->video;next.originalQuality=media->originalQuality;next.folder=media->videoFolder;next.identity=media->folder;next.hasStems=media->hasStems;next.mask=media->mask;next.stemLevels=media->stemLevels;}x=std::move(next);lastRevision=revision;return true;}

 void rememberEditorSize(int w,int h){if(w>=680&&h>=480)editorSize.store((std::clamp(w,680,1320)<<16)|std::clamp(h,480,900));}
 std::array<int,2> rememberedEditorSize()const{const int v=editorSize.load();return {{v>>16,v&65535}};}
 void getStateInformation(MemoryBlock& dest)override{std::lock_guard<std::mutex> g(mu);XmlElement root("BASample");auto dims=rememberedEditorSize();if(lastRestoredState){auto copy=*lastRestoredState;copy.setAttribute("editorWidth",dims[0]);copy.setAttribute("editorHeight",dims[1]);copyXmlToBinary(copy,dest);return;}root.setAttribute("editorWidth",dims[0]);root.setAttribute("editorHeight",dims[1]);if(media){root.setAttribute("analysisVersion",media->analysisVersion);root.setAttribute("source",media->persistent.existsAsFile()?media->persistent.getFullPathName():media->original.getFullPathName());root.setAttribute("originalSource",media->original.getFullPathName());if(media->persistent.existsAsFile())root.setAttribute("backupSource",media->persistent.getFullPathName());root.setAttribute("stemsSaved",media->hasStems&&media->stemsCached&&media->persistent.existsAsFile());root.setAttribute("stemMask",media->mask);for(int k=0;k<4;++k)root.setAttribute("stemLevel"+String(k),(double)media->stemLevels[k]);root.setAttribute("originalQuality",media->originalQuality);root.setAttribute("bpmQuery",media->bpmQuery);}auto&s=session.state();root.setAttribute("globalPitch",s.globalPitch);root.setAttribute("adaptive",s.adaptive);root.setAttribute("bpm",s.bpm);root.setAttribute("phase",s.phase);root.setAttribute("sync",s.sync);root.setAttribute("gate",s.gate);root.setAttribute("playback",(int)s.playback);root.setAttribute("mono",s.mono);root.setAttribute("snap",s.snap);root.setAttribute("bank",s.bank);for(auto c:s.chops){auto* e=root.createNewChildElement("cut");e->setAttribute("start",c.start);e->setAttribute("end",c.end);e->setAttribute("lock",c.locked);e->setAttribute("reverse",c.reverse);e->setAttribute("gain",(double)c.gain);e->setAttribute("pitch",c.pitch);e->setAttribute("customRange",c.customRange);e->setAttribute("reverseSlice",c.reverseSlice);}copyXmlToBinary(root,dest);}
 void setStateInformation(const void* data,int size)override{auto root=getXmlFromBinary(data,size);if(!root||!root->hasTagName("BASample"))return;rememberEditorSize(std::clamp(root->getIntAttribute("editorWidth",1050),680,1320),std::clamp(root->getIntAttribute("editorHeight",650),480,900));String path=root->getStringAttribute("source");if(path.isEmpty())return;ba::State s;s.globalPitch=root->getDoubleAttribute("globalPitch",0);s.adaptive=root->getBoolAttribute("adaptive",false);s.bpm=root->getDoubleAttribute("bpm",120);s.phase=root->getDoubleAttribute("phase",0);s.sync=root->getBoolAttribute("sync",true);s.gate=root->getBoolAttribute("gate",true);s.playback=static_cast<ba::Playback>(jlimit(0,3,root->getIntAttribute("playback",s.gate?3:2)));s.mono=root->getBoolAttribute("mono",!root->hasAttribute("playback")?false:true);s.snap=root->getBoolAttribute("snap",true);s.bank=root->getIntAttribute("bank",0);for(auto* e:root->getChildIterator()){if(e->hasTagName("cut")&&s.chops.size()<1024)s.chops.push_back({e->getDoubleAttribute("start"),e->getDoubleAttribute("end"),e->getBoolAttribute("lock"),e->getBoolAttribute("reverse"),(float)e->getDoubleAttribute("gain",1),e->getDoubleAttribute("pitch",0),e->getBoolAttribute("customRange",false),e->getBoolAttribute("reverseSlice",false)});}{std::lock_guard<std::mutex> g(mu);lastRestoredState=std::make_unique<XmlElement>(*root);}File original(path);if(!original.existsAsFile()){auto alternate=root->getStringAttribute("originalSource");if(alternate.isNotEmpty()&&File(alternate).existsAsFile())original=File(alternate);}auto backup=root->getStringAttribute("backupSource");File use=backup.isNotEmpty()&&File(backup).existsAsFile()?File(backup):original;load(use,s,root->getBoolAttribute("originalQuality",true),jlimit(0,15,root->getIntAttribute("stemMask",15)),root->getBoolAttribute("stemsSaved",false),[&]{ba::StemLevels levels;for(int k=0;k<4;++k)levels[k]=ba::sanitizeStemLevel((float)root->getDoubleAttribute("stemLevel"+String(k),1.));return levels;}(),jlimit(1,5,root->getIntAttribute("analysisVersion",1)));}
 std::atomic<int> videoCacheProgress{-1};
 // All window access is on the JUCE message thread. The independent feed survives delayed destruction.
 std::shared_ptr<DetachedVideo> detachedWindow;
 std::shared_ptr<VideoFeed> videoFeed=std::make_shared<VideoFeed>();
 void refreshVideoFeed(){std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g)return;videoFeed->video=media&&media->video;videoFeed->folder=videoFeed->video?media->videoFolder:File();}
 void shutdownDetached();
 int audioPad=-1;std::atomic<unsigned int> playbackSequence{0};std::atomic<int> playbackPad{-1};std::atomic<double> playbackOrigin{-1},playbackPosition{-1};std::atomic<bool> playbackActive{false};
 void publishPlayback(PlaybackDisplay v){playbackSequence.fetch_add(1);playbackPad.store(v.pad);playbackOrigin.store(v.origin);playbackPosition.store(v.position);playbackActive.store(v.active);playbackSequence.fetch_add(1);}
 bool readPlayback(PlaybackDisplay& v)const{auto a=playbackSequence.load();if(a&1u)return false;PlaybackDisplay next{playbackPad.load(),playbackOrigin.load(),playbackPosition.load(),playbackActive.load()};if(a!=playbackSequence.load())return false;v=next;return true;}
 std::atomic<double> hostBpm{120},playPos{-1};std::atomic<int> preview{-1};std::atomic<bool> stopRequested{false},sourcePlaying{false},hostTransportRunning{false};
private:
 void timerCallback()override{servicePending();refreshVideoFeed();}
 std::atomic<int> editorSize{(1050<<16)|650};
 std::mutex mu;std::unique_ptr<XmlElement> lastRestoredState;std::shared_ptr<Media> media;ba::Session session;ba::Player player;ba::SourceTransport sourceTransport;std::thread worker,stemWorker,videoWorker;std::atomic<bool> videoCancel{false};std::atomic<bool> busy{false},closing{false},stemBusy{false},stemCancel{false};String stemStatus;int revision=0;double outRate=44100;bool wasPlaying=false;String status="Open MP3 / MP4 / WAV";struct Pending{File file;ba::State state;bool quality;int mask;bool stems;ba::StemLevels levels;int modern;};std::optional<Pending> pendingRestore;
};
// Dedicated preview decoder. A new request replaces the pending request, never grows a queue.
// JPEG decode and scaling run outside both the UI and audio callbacks.
class FrameLoader {
public:
 struct Request {File folder;int index=-1,width=0,height=0;bool operator==(const Request& o)const{return folder==o.folder&&index==o.index&&width==o.width&&height==o.height;}};
 struct Result {Request request;Image image;};
 FrameLoader():thread([this]{run();}){}
 ~FrameLoader(){ {std::lock_guard<std::mutex> g(mu);closing=true;pending.reset();} cv.notify_one();if(thread.joinable())thread.join();}
 void request(Request r){ {std::lock_guard<std::mutex> g(mu);if(last&&*last==r)return;last=r;pending=std::move(r);}cv.notify_one();}
 std::optional<Result> take(){std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g||!ready)return {};auto out=std::move(ready);ready.reset();return out;}
 void clear(){std::lock_guard<std::mutex> g(mu);pending.reset();ready.reset();last.reset();++epoch;}
private:
 void run(){for(;;){Request r;unsigned int version;{std::unique_lock<std::mutex> g(mu);cv.wait(g,[this]{return closing||pending.has_value();});if(closing)return;r=std::move(*pending);pending.reset();version=epoch;}
  auto f=r.folder.getChildFile(String::formatted("frame_%06d.jpg",r.index));Image im=ImageFileFormat::loadFrom(f);
  if(im.isValid()&&r.width>0&&r.height>0){double factor=std::min(1.,std::min((double)r.width/im.getWidth(),(double)r.height/im.getHeight()));if(factor<1.)im=im.rescaled(std::max(1,(int)std::round(im.getWidth()*factor)),std::max(1,(int)std::round(im.getHeight()*factor)),Graphics::mediumResamplingQuality);}
  {std::lock_guard<std::mutex> g(mu);if(closing)return;if(version==epoch)ready=Result{std::move(r),std::move(im)};}
 }}
 std::mutex mu;std::condition_variable cv;std::optional<Request> pending,last;std::optional<Result> ready;bool closing=false;unsigned int epoch=0;std::thread thread;
};
// Separate native desktop window owned by the processor; independent of editor lifetime.
class DetachedVideo final:public DocumentWindow,private Timer {
 class Canvas final:public Component {
 public:
  explicit Canvas(DetachedVideo& w):owner(w){setOpaque(true);setWantsKeyboardFocus(false);setMouseClickGrabsKeyboardFocus(false);}
  void paint(Graphics& g)override{g.fillAll(Colours::black);if(image.isValid())g.drawImageWithin(image,0,0,getWidth(),getHeight(),owner.fill?RectanglePlacement::fillDestination:RectanglePlacement::centred);}
  void mouseDown(const MouseEvent& e)override{if(e.mods.isPopupMenu()){owner.menu();return;}if(owner.borderless&&!owner.isFullScreen())dragger.startDraggingComponent(&owner,e);}
  void mouseDrag(const MouseEvent& e)override{if(e.mods.isLeftButtonDown()&&owner.borderless&&!owner.isFullScreen())dragger.dragComponent(&owner,e,nullptr);}
  void mouseDoubleClick(const MouseEvent& e)override{if(e.mods.isLeftButtonDown())owner.toggleFull();}
  bool keyPressed(const KeyPress& k)override{return owner.keyPressed(k);}
  Image image;
 private:DetachedVideo& owner;ComponentDragger dragger;
 };
public:
 explicit DetachedVideo(std::shared_ptr<VideoFeed> source):DocumentWindow("PALM VIDEO #"+String(++nextId),Colours::black,DocumentWindow::closeButton|DocumentWindow::maximiseButton,
#if JUCE_MAC
 false
#else
 true
#endif
 ),feed(std::move(source)){
  setUsingNativeTitleBar(true);setResizable(true,false);setResizeLimits(180,120,7680,4320);canvas=new Canvas(*this);setContentOwned(canvas,false);setContentComponentSize(640,360);centreWithSize(getWidth(),getHeight());setAlwaysOnTop(false);setWantsKeyboardFocus(false);setMouseClickGrabsKeyboardFocus(false);
#if JUCE_MAC
  addToDesktop(getDesktopWindowStyleFlags());
#endif
 }
#if JUCE_MAC
 int getDesktopWindowStyleFlags() const override{return DocumentWindow::getDesktopWindowStyleFlags()|ComponentPeer::windowIgnoresKeyPresses;}
#endif
 ~DetachedVideo() override{stopTimer();}
 void closeButtonPressed()override{requested=false;stopTimer();loader.clear();if(isFullScreen())setFullScreen(false);setVisible(false);}
 bool keyPressed(const KeyPress& k)override{
#if JUCE_WINDOWS
 if(k.getKeyCode()==KeyPress::spaceKey&&hostWindow&&IsWindow(hostWindow)){auto h=hostWindow;SetForegroundWindow(hostWindow);auto keyBits=(LPARAM)(1u|(MapVirtualKeyW(VK_SPACE,MAPVK_VK_TO_VSC)<<16));PostMessageW(h,WM_KEYDOWN,VK_SPACE,keyBits);PostMessageW(h,WM_KEYUP,VK_SPACE,keyBits|0xC0000000u);return true;}
#endif
 if(k.getKeyCode()==KeyPress::escapeKey){if(isFullScreen())setFullScreen(false);else closeButtonPressed();return true;}return false;}
 bool isDetached()const{return requested;}
 void showVideo(const Image& im){updateFrame(im);requested=true;
#if JUCE_WINDOWS
  rememberHost();
#endif
  applyNoActivate();setVisible(true);setMinimised(false);applyNoActivate();updateHostVisibility();startTimerHz(30);}
 void applyNoActivate(){
#if JUCE_WINDOWS
  if(auto* h=(getPeer()?static_cast<HWND>(getPeer()->getNativeHandle()):nullptr)){auto ex=GetWindowLongPtrW(h,GWL_EXSTYLE);if(!(ex&WS_EX_NOACTIVATE)){SetWindowLongPtrW(h,GWL_EXSTYLE,ex|WS_EX_NOACTIVATE);SetWindowPos(h,nullptr,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);}}
#endif
 }
 void rememberHost(){
#if JUCE_WINDOWS
  auto f=GetForegroundWindow();DWORD pid=0;if(f)GetWindowThreadProcessId(f,&pid);auto h=(getPeer()?static_cast<HWND>(getPeer()->getNativeHandle()):nullptr);if(pid==GetCurrentProcessId()&&f!=h){auto root=GetAncestor(f,GA_ROOTOWNER);if(root&&root!=h)hostWindow=root;else hostWindow=f;}
#endif
 }
 void updateHostVisibility(){
#if JUCE_WINDOWS
  auto h=(getPeer()?static_cast<HWND>(getPeer()->getNativeHandle()):nullptr);if(!h)return;auto f=GetForegroundWindow();DWORD pid=0;if(f)GetWindowThreadProcessId(f,&pid);bool hostActive=pid==GetCurrentProcessId();if(f==h&&hostWindow&&IsWindow(hostWindow)){SetForegroundWindow(hostWindow);}else if(hostActive)rememberHost();applyNoActivate();if(!IsWindowVisible(h))ShowWindow(h,SW_SHOWNOACTIVATE);const bool topmost=pinWithinHost&&hostActive;if(((GetWindowLongPtrW(h,GWL_EXSTYLE)&WS_EX_TOPMOST)!=0)!=topmost)SetWindowPos(h,topmost?HWND_TOPMOST:HWND_NOTOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
#else
  #if JUCE_MAC
  if(getPeer())palmMacVideoWindow(getPeer()->getNativeHandle(),pinWithinHost);
  #else
  setAlwaysOnTop(pinWithinHost);
  #endif
#endif
 }

 void updateFrame(const Image& im){canvas->image=im;canvas->repaint();}
 juce::Rectangle<int> videoBounds()const{return fill?juce::Rectangle<int>():canvas->getLocalBounds();}
 void toggleFull(){setFullScreen(!isFullScreen());}
 void setClean(bool clean){if(isFullScreen())setFullScreen(false);auto old=canvas->getLocalBounds();borderless=clean;setUsingNativeTitleBar(!clean);setTitleBarButtonsRequired(clean?0:DocumentWindow::closeButton|DocumentWindow::maximiseButton,false);setTitleBarHeight(clean?0:24);setResizable(true,false);setContentComponentSize(old.getWidth(),old.getHeight());}
 // The presets set the canvas dimensions; users may then freely resize.
 void format(double ratio){if(isFullScreen())setFullScreen(false);if(ratio<=0){auto im=canvas->image;if(!im.isValid())return;ratio=(double)im.getWidth()/im.getHeight();}auto dims=ba::ui::videoPreset(ratio);setContentComponentSize(dims[0],dims[1]);}
 void menu(){PopupMenu m;m.addItem(1,"Stay above FL Studio (OBS capture stays active)",true,pinWithinHost);m.addItem(2,"Borderless / clean capture",true,borderless);m.addItem(3,"Fill frame (crop)",true,fill);m.addSeparator();m.addItem(4,"Original aspect ratio",canvas->image.isValid());m.addItem(5,"16:9 landscape");m.addItem(6,"9:16 portrait / TikTok");m.addItem(7,"1:1 square");m.addSeparator();m.addItem(8,isFullScreen()?"Exit fullscreen":"Fullscreen");m.addItem(9,"Reattach video");Component::SafePointer<DetachedVideo> safe(this);m.showMenuAsync(PopupMenu::Options(),[safe](int id){if(auto* w=safe.getComponent()){switch(id){case 1:w->pinWithinHost=!w->pinWithinHost;w->updateHostVisibility();break;case 2:w->setClean(!w->borderless);break;case 3:w->fill=!w->fill;w->canvas->repaint();break;case 4:w->format(0);break;case 5:w->format(16./9);break;case 6:w->format(9./16);break;case 7:w->format(1);break;case 8:w->toggleFull();break;case 9:w->closeButtonPressed();break;default:break;}}});}
private:
 void timerCallback()override{
  if(!feed->alive.load()){closeButtonPressed();return;}updateHostVisibility();
  if(!feed->video){if(lastFolder!=File()){loader.clear();lastFolder=File();updateFrame(Image());}return;}
  
  if(lastFolder!=feed->folder){lastFolder=feed->folder;lastIndex=0;loader.clear();updateFrame(Image());}
  const int index=ba::ui::videoFrameIndex(feed->position.load(std::memory_order_relaxed),lastIndex,previewFps);lastIndex=index;
  auto bounds=videoBounds();loader.request({lastFolder,index,bounds.getWidth(),bounds.getHeight()});
  if(auto ready=loader.take())if(ready->image.isValid()&&ready->request.folder==lastFolder&&std::abs(ready->request.index-index)<=3)updateFrame(ready->image);
 }
 inline static unsigned nextId=0;Canvas* canvas=nullptr;bool borderless=false,fill=false,requested=false,pinWithinHost=true;
#if JUCE_WINDOWS
 HWND hostWindow=nullptr;
#endif
 std::shared_ptr<VideoFeed> feed;FrameLoader loader;File lastFolder;int lastIndex=0;
};
void Processor::shutdownDetached(){
 videoFeed->alive.store(false);auto w=std::move(detachedWindow);if(!w)return;
 auto* mm=MessageManager::getInstanceWithoutCreating();if(mm&& !mm->isThisTheMessageThread()){if(MessageManager::callAsync([w]{w->closeButtonPressed();}))return;}
 // Normally the host destroys processors on the message thread; no editor pointer is retained.
 w->closeButtonPressed();
}
static Colour padColour(int i){return Colour(ba::ui::padColourValue(i));}
class TerminalLook final:public LookAndFeel_V4 {
public:
 static Font mono(float size){return Font(FontOptions(Font::getDefaultMonospacedFontName(),size,Font::plain));}
 TerminalLook(){setColour(TextButton::buttonColourId,Colour(0xff111111));setColour(TextButton::textColourOffId,Colour(0xffeeeeee));setColour(TextButton::textColourOnId,Colours::white);setColour(ComboBox::backgroundColourId,Colour(0xff111111));setColour(ComboBox::outlineColourId,Colour(0xff777777));setColour(ComboBox::textColourId,Colours::white);setColour(ComboBox::arrowColourId,Colours::white);setColour(TextEditor::backgroundColourId,Colour(0xff101010));setColour(TextEditor::textColourId,Colours::white);setColour(TextEditor::outlineColourId,Colour(0xff777777));setColour(Slider::trackColourId,Colour(0xffa0a0a0));setColour(Slider::thumbColourId,Colours::white);setColour(Slider::backgroundColourId,Colour(0xff292929));setColour(Slider::textBoxTextColourId,Colours::white);setColour(Slider::textBoxBackgroundColourId,Colour(0xff101010));setColour(Slider::textBoxOutlineColourId,Colour(0xff777777));setColour(PopupMenu::backgroundColourId,Colour(0xff101010));setColour(PopupMenu::textColourId,Colours::white);setColour(PopupMenu::highlightedBackgroundColourId,Colour(0xff244426));}
 Font getTextButtonFont(TextButton&,int h)override{return mono(std::clamp(h*.48f,10.f,16.f));}
 Font getComboBoxFont(ComboBox& c)override{return mono(std::clamp(c.getHeight()*.48f,10.f,15.f));}
 Font getLabelFont(Label& l)override{return mono(std::clamp(l.getHeight()*.55f,10.f,15.f));}
 void drawButtonBackground(Graphics& g,Button& b,const Colour& base,bool hover,bool down)override{auto r=b.getLocalBounds().toFloat().reduced(.75f);if(b.getProperties().contains("palmPad")){const bool selected=(bool)b.getProperties()["palmSelected"],playing=(bool)b.getProperties()["palmPlaying"];g.setColour(!b.isEnabled()?Colour(0xff121212):base.withMultipliedBrightness(playing?.43f:selected?.30f:down?.29f:hover?.25f:.16f));g.fillRoundedRectangle(r,2.f);g.setColour(b.isEnabled()?base.withAlpha(selected||playing?1.f:.78f):Colour(0xff363636));g.drawRoundedRectangle(r,2.f,playing?2.5f:selected?2.f:1.f);if(b.isEnabled())g.fillRect(r.getX()+3.f,r.getY()+3.f,3.f,std::max(0.f,r.getHeight()-6.f));return;}bool active=base.getGreen()>base.getRed()+12;g.setColour(!b.isEnabled()?Colour(0xff121212):active?Colour(0xff142717):Colour(down?0xff373737:hover?0xff262626:0xff151515));g.fillRoundedRectangle(r,2.f);g.setColour(!b.isEnabled()?Colour(0xff363636):active?Colour(0xff55ed48):Colour(0xff969696));g.drawRoundedRectangle(r,2.f,active?1.5f:1.f);}
};
// Small vector palm, independent of external font files or bitmap assets.
static void palmMark(Graphics& g,juce::Rectangle<float> bounds,Colour c){Graphics::ScopedSaveState save(g);g.addTransform(AffineTransform::scale(bounds.getWidth()/32.f,bounds.getHeight()/32.f).translated(bounds.getX(),bounds.getY()));g.setColour(c);Path trunk;trunk.startNewSubPath(13,30);trunk.quadraticTo(20,15,16,8);g.strokePath(trunk,PathStrokeType(2.1f));for(auto tip:std::array<Point<float>,6>{{{2,8},{4,16},{10,2},{24,2},{30,10},{26,18}}}){Path leaf;leaf.startNewSubPath(16,8);leaf.quadraticTo((16+tip.x)*.5f,tip.y-5,tip.x,tip.y);g.strokePath(leaf,PathStrokeType(1.6f));}g.drawLine(7,30,23,30,1.f);}
class FirstLaunch final:public Component {
public:
 explicit FirstLaunch(ba_install::Installer& i):installer(i){
  addAndMakeVisible(install);addAndMakeVisible(cancel);addAndMakeVisible(later);
  install.onClick=[this]{installer.start(true,true);refresh();};
  cancel.onClick=[this]{installer.cancel();};later.onClick=[this]{setVisible(false);};
  setAlwaysOnTop(true);refresh();
 }
 void show(){setVisible(true);toFront(false);refresh();}
 void refresh(){const bool running=installer.running(),ready=ba_install::allReady();auto message=installer.message();int n=ready&&!running?100:std::min(99,installer.percent());if(running==lastRunning&&ready==lastReady&&message==lastMessage&&n==lastPercent)return;lastRunning=running;lastReady=ready;lastMessage=message;lastPercent=n;install.setButtonText(n>0?"RETRY / RESUME":"INSTALL ALL");install.setEnabled(!running&&!ready);cancel.setEnabled(running);later.setButtonText(ready?"CONTINUE":"LATER");repaint();}
 void resized()override{auto row=getLocalBounds().reduced(18).removeFromBottom(34);auto w=row.getWidth()/3;install.setBounds(row.removeFromLeft(w).reduced(2));cancel.setBounds(row.removeFromLeft(w).reduced(2));later.setBounds(row.reduced(2));}
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));g.setColour(Colour(0xff646464));g.drawRect(getLocalBounds(),1);auto r=getLocalBounds().reduced(18);g.setFont(TerminalLook::mono(18.f));g.setColour(Colour(0xff55ed48));g.drawFittedText("~/ PALM // FIRST LAUNCH",r.removeFromTop(30),Justification::centredLeft,1);g.setFont(TerminalLook::mono(12.f));g.setColour(Colours::white);g.drawFittedText("FFMPEG      "+String(ba_install::videoTool().existsAsFile()?"[READY]":"[MISSING]"),r.removeFromTop(23),Justification::centredLeft,1);g.drawFittedText("AI RUNTIME  "+String(ba_install::internalReady()?"[READY]":"[MISSING]"),r.removeFromTop(23),Justification::centredLeft,1);g.setColour(Colour(0xffaaaaaa));g.drawFittedText("One-time setup // AI model: 90.6 MB via HTTPS",r.removeFromTop(25),Justification::centredLeft,1);g.drawFittedText("Install in your user folder. No Python or admin required.",r.removeFromTop(25),Justification::centredLeft,1);g.setColour(Colour(0xff55ed48));g.setFont(TerminalLook::mono(24.f));g.drawText(String(std::max(0,lastPercent))+"%",r.removeFromTop(32),Justification::centredLeft);auto bar=r.removeFromTop(8);g.setColour(Colour(0xff303030));g.fillRect(bar);g.setColour(Colour(0xff55ed48));g.fillRect(bar.withWidth(bar.getWidth()*std::max(0,lastPercent)/100));r.removeFromTop(8);g.setColour(Colours::white);g.setFont(TerminalLook::mono(12.f));g.drawFittedText(lastReady&&!lastRunning?"[OK] All engines ready":lastMessage.isEmpty()?"[WAIT] Click INSTALL ALL to begin":lastMessage,r.removeFromTop(44),Justification::centredLeft,2);}
private:
 ba_install::Installer& installer;TextButton install{"INSTALL ALL"},cancel{"CANCEL"},later{"LATER"};bool lastRunning=false,lastReady=false;int lastPercent=-1;String lastMessage;
};
// ONLINE SAMPLING: download tools only on explicit request. No shell, browser cookies,
// accounts, playlists or live streams. Persistent media is never removed on editor close.
class OnlineDownload {
public:
 ~OnlineDownload(){cancel=true;if(worker.joinable())worker.join();}
 std::atomic<bool> active{false},cancel{false};std::atomic<int> percent{-1};
 String status(){std::lock_guard<std::mutex> l(mu);return message;}
 File take(){std::lock_guard<std::mutex> l(mu);auto f=ready;ready=File();return f;}
 void start(const String& id){if(active.exchange(true))return;if(worker.joinable())worker.join();cancel=false;percent=-1;{std::lock_guard<std::mutex> l(mu);ready=File();message="Preparing online engine...";}try{worker=std::thread([this,id]{try{download(id);}catch(const std::exception& e){report(String(e.what()));percent=-1;}catch(...){report("Online import failed");percent=-1;}active=false;});}catch(...){active=false;report("Cannot start download");}}
private:
 std::thread worker;std::mutex mu;String message;File ready;
 void report(String s){std::lock_guard<std::mutex> l(mu);message=std::move(s);}
 void check(){if(cancel.load())throw std::runtime_error("Cancelled - no sample replaced");}
#if JUCE_WINDOWS
 // Create a private job so cancellation also stops JS runtime child processes.
 static std::wstring quote(const String& s){std::wstring out=L"\"";const wchar_t* text=s.toWideCharPointer();size_t slashes=0;for(;*text;++text){if(*text==L'\\'){++slashes;continue;}if(*text==L'\"'){out.append(slashes*2+1,L'\\');out+=L'\"';}else{out.append(slashes,L'\\');out+=*text;}slashes=0;}out.append(slashes*2,L'\\');out+=L'\"';return out;}
 bool run(const StringArray& args,const File& log,int timeout,const std::function<void()>& update={}){
  check();if(args.isEmpty())return false;SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES),nullptr,TRUE};
  HANDLE output=CreateFileW(log.getFullPathName().toWideCharPointer(),GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
  HANDLE input=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
  HANDLE job=CreateJobObjectW(nullptr,nullptr);if(output==INVALID_HANDLE_VALUE||input==INVALID_HANDLE_VALUE||!job){if(output!=INVALID_HANDLE_VALUE)CloseHandle(output);if(input!=INVALID_HANDLE_VALUE)CloseHandle(input);if(job)CloseHandle(job);return false;}
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if(!SetInformationJobObject(job,JobObjectExtendedLimitInformation,&limits,sizeof(limits))){CloseHandle(input);CloseHandle(output);CloseHandle(job);return false;}
  // Restrict inheritance to the two redirected handles, not arbitrary DAW handles.
  SIZE_T size=0;InitializeProcThreadAttributeList(nullptr,1,0,&size);std::vector<unsigned char> storage(size);auto attrs=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if(!InitializeProcThreadAttributeList(attrs,1,0,&size)){CloseHandle(input);CloseHandle(output);CloseHandle(job);return false;}HANDLE inherited[]={input,output};
  if(!UpdateProcThreadAttribute(attrs,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,inherited,sizeof(inherited),nullptr,nullptr)){DeleteProcThreadAttributeList(attrs);CloseHandle(input);CloseHandle(output);CloseHandle(job);return false;}
  STARTUPINFOEXW si{};si.StartupInfo.cb=sizeof(si);si.StartupInfo.dwFlags=STARTF_USESTDHANDLES;si.StartupInfo.hStdInput=input;si.StartupInfo.hStdOutput=output;si.StartupInfo.hStdError=output;si.lpAttributeList=attrs;
  std::wstring command;for(const auto& a:args){if(!command.empty())command+=L' ';command+=quote(a);}PROCESS_INFORMATION pi{};
  bool launched=CreateProcessW(args[0].toWideCharPointer(),command.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW|CREATE_SUSPENDED|EXTENDED_STARTUPINFO_PRESENT,nullptr,nullptr,&si.StartupInfo,&pi)!=FALSE;
  DeleteProcThreadAttributeList(attrs);CloseHandle(input);CloseHandle(output);if(!launched){CloseHandle(job);return false;}
  if(!AssignProcessToJobObject(job,pi.hProcess)||ResumeThread(pi.hThread)==DWORD(-1)){TerminateProcess(pi.hProcess,1);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);CloseHandle(job);return false;}CloseHandle(pi.hThread);
  auto start=std::chrono::steady_clock::now();bool finished=false;try{for(;;){DWORD wait=WaitForSingleObject(pi.hProcess,200);if(wait==WAIT_OBJECT_0){finished=true;break;}if(wait!=WAIT_TIMEOUT||cancel.load()||std::chrono::steady_clock::now()-start>std::chrono::milliseconds(timeout))break;if(update)update();}}catch(...){TerminateJobObject(job,1);CloseHandle(pi.hProcess);CloseHandle(job);throw;}
  if(!finished){TerminateJobObject(job,1);WaitForSingleObject(pi.hProcess,1000);}DWORD code=1;if(finished)GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hProcess);CloseHandle(job);check();return finished&&code==0;
 }
 bool fetch(const String& url,const File& dst,const File& log,int64 bytes=0){if(!url.startsWith("https://"))return false;auto curl=ba_install::systemTool("curl.exe");StringArray a={curl.getFullPathName(),"--fail","--location","--silent","--show-error","--connect-timeout","15","--max-time","300","--max-filesize",String(bytes>0?bytes:4000000),"--proto","=https","--proto-redir","=https","--output",dst.getFullPathName(),url};return run(a,log,310000,[&]{if(bytes>0)percent.store((int)std::clamp<int64>(dst.getSize()*100/bytes,0,99));});}
 bool verify(const File& f,String sha,const File& log){if(sha.length()!=64||!sha.containsOnly("0123456789abcdefABCDEF"))return false;auto cert=ba_install::systemTool("certutil.exe");if(!run({cert.getFullPathName(),"-hashfile",f.getFullPathName(),"SHA256"},log,30000))return false;for(const auto& line:StringArray::fromLines(log.loadFileAsString()))if(line.removeCharacters(" \t\r").equalsIgnoreCase(sha))return true;return false;}
 File tool(const File& root,const String& repo,const String& asset,const String& exe,const File& stage){auto final=root.getChildFile(exe);auto marker=root.getChildFile(exe+".verified");if(final.existsAsFile()&&marker.existsAsFile())return final;
  report("Resolving "+exe+" from official GitHub release...");percent=-1;auto meta=stage.getChildFile("release.json"),log=stage.getChildFile("engine.log");if(!fetch("https://api.github.com/repos/"+repo+"/releases/latest",meta,log))throw std::runtime_error("Cannot retrieve official engine release");auto json=JSON::parse(meta.loadFileAsString());auto list=json.getProperty("assets",var());String url,sha;int64 bytes=0;if(auto* arr=list.getArray())for(const auto& entry:*arr){if(entry.getProperty("name",var()).toString()!=asset)continue;url=entry.getProperty("browser_download_url",var()).toString();sha=entry.getProperty("digest",var()).toString();bytes=(int64)entry.getProperty("size",var());break;}
  if(!url.startsWith("https://github.com/"+repo+"/releases/download/")||!sha.startsWith("sha256:")||sha.length()!=71||bytes<1000||bytes>200000000)throw std::runtime_error("Official asset or SHA-256 digest unavailable");auto payload=stage.getChildFile(asset);report("Installing "+exe+" (download)");percent=0;if(!fetch(url,payload,log,bytes)||payload.getSize()!=bytes||!verify(payload,sha.substring(7),log))throw std::runtime_error("Engine download integrity verification failed");check();report("Checking "+exe+"...");percent=99;auto binary=payload;if(asset.endsWith(".zip")){ZipFile zip(payload);int index=zip.getIndexOfFileName(exe);if(index<0)throw std::runtime_error("Runtime archive invalid");auto* info=zip.getEntry(index);if(!info||info->uncompressedSize<1000||info->uncompressedSize>200000000)throw std::runtime_error("Runtime archive size invalid");binary=stage.getChildFile(exe);{std::unique_ptr<InputStream> in(zip.createStreamForEntry(index));FileOutputStream out(binary);if(!in||!out.openedOk()||out.writeFromInputStream(*in,info->uncompressedSize)!=info->uncompressedSize)throw std::runtime_error("Runtime extraction failed");out.flush();if(out.getStatus().failed())throw std::runtime_error("Runtime write failed");}}
  if(!run({binary.getFullPathName(),"--version"},log,30000))throw std::runtime_error("Downloaded runtime failed self-test");if(final.exists()&&!final.deleteFile())throw std::runtime_error("Runtime in use - close other PALM instances");if(!binary.moveFileTo(final)||!marker.replaceWithText(sha))throw std::runtime_error("Cannot activate online engine");return final;}
#elif JUCE_MAC
 bool run(const StringArray& args,const File& log,int timeout,const std::function<void()>& update={}){
  check();if(args.isEmpty())return false;
  std::vector<std::string> storage;for(auto& a:args)storage.push_back(a.toStdString());std::vector<char*> argv;for(auto& a:storage)argv.push_back(a.data());argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;posix_spawnattr_t attr;
  if(posix_spawn_file_actions_init(&actions))return false;
  if(posix_spawnattr_init(&attr)){posix_spawn_file_actions_destroy(&actions);return false;}
  int e=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
  if(!e)e=posix_spawn_file_actions_addopen(&actions,STDOUT_FILENO,log.getFullPathName().toRawUTF8(),O_WRONLY|O_CREAT|O_TRUNC,0600);
  if(!e)e=posix_spawn_file_actions_adddup2(&actions,STDOUT_FILENO,STDERR_FILENO);
  if(!e)e=posix_spawnattr_setpgroup(&attr,0);
  if(!e)e=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_CLOEXEC_DEFAULT);
  pid_t pid=0;if(!e)e=posix_spawn(&pid,argv[0],&actions,&attr,argv.data(),*_NSGetEnviron());
  posix_spawn_file_actions_destroy(&actions);posix_spawnattr_destroy(&attr);if(e)return false;
  struct Guard{pid_t p;~Guard(){if(p>0){kill(-p,SIGKILL);int st;while(waitpid(p,&st,0)<0&&errno==EINTR){}}}} guard{pid};
  auto start=std::chrono::steady_clock::now();int st=0;
  for(;;){auto w=waitpid(pid,&st,WNOHANG);if(w==pid){guard.p=0;check();return WIFEXITED(st)&&WEXITSTATUS(st)==0;}if(w<0&&errno!=EINTR)return false;check();if(std::chrono::steady_clock::now()-start>std::chrono::milliseconds(timeout))return false;if(update)update();std::this_thread::sleep_for(std::chrono::milliseconds(200));}
 }
#endif
 void download(const String& id){
#if JUCE_WINDOWS || JUCE_MAC
  auto base=ba_install::root().getChildFile("Online-033");if(base.createDirectory().failed())throw std::runtime_error("Cannot create online engine folder");InterProcessLock lock("PALM.Online.033");if(!lock.enter(0))throw std::runtime_error("Another PALM instance is importing online audio");struct Unlock{InterProcessLock& l;~Unlock(){l.exit();}} unlock{lock};auto stage=base.getChildFile("stage-"+Uuid().toString());if(stage.createDirectory().failed())throw std::runtime_error("Cannot create download folder");struct Cleanup{File dir;~Cleanup(){dir.deleteRecursively();}} cleanup{stage};
  auto target=mediaStore().getChildFile("youtube-"+id);auto compact=target.getChildFile("compact-1080-v1.mp4");auto ff=ba_install::videoTool();auto log=stage.getChildFile("download.log");
  auto cachedValid=[&](const File& f){if(!f.existsAsFile()||f.getSize()<=1024)return false;if(!ff.existsAsFile())return true;return run({ff.getFullPathName(),"-nostdin","-v","error","-i",f.getFullPathName(),"-t","0.2","-map","0:a:0","-map","0:v:0","-f","null","-"},log,30000);};
  report("Checking existing sample cache...");Array<File> candidates;candidates.add(compact);if(target.isDirectory())for(const auto& f:target.findChildFiles(File::findFiles,false,"compact-1080-*.mp4"))if(f!=compact)candidates.add(f);for(const auto* name:{"sample.mp4","sample.webm","sample.mkv"})candidates.add(target.getChildFile(name));
  for(const auto& f:candidates)if(cachedValid(f)){check();std::lock_guard<std::mutex> l(mu);ready=f;message="Cached video reused // no download // "+String(f.getSize()/1000000.0,2)+" MB";percent=100;return;}
  if(!ff.existsAsFile())throw std::runtime_error("Install video engine from ENGINES first, then retry URL");
  // An invalid cached path can still be referenced by an old FLP. Never overwrite it.
  if(compact.exists())compact=target.getChildFile("compact-1080-"+Uuid().toString()+".mp4");
  auto failWithLog=[&](const char* reason){auto tail=log.loadFileAsString();base.getChildFile("last-error.txt").replaceWithText(String(reason)+"\n"+tail.substring(std::max(0,tail.length()-12000)));throw std::runtime_error(reason);};
  
#if JUCE_MAC
  auto yt=ba_install::assets().getChildFile("video/yt-dlp");auto js=ba_install::assets().getChildFile("video/deno");if(!yt.existsAsFile()||!js.existsAsFile())throw std::runtime_error("Online tools missing - reinstall PALM package");
#else
  auto yt=tool(base,"yt-dlp/yt-dlp","yt-dlp.exe","yt-dlp.exe",stage);auto js=tool(base,"denoland/deno","deno-x86_64-pc-windows-msvc.zip","deno.exe",stage);
#endif
  report("Downloading HD video + audio (720p / 1080p)...");percent=-1;
  StringArray args={yt.getFullPathName(),"--ignore-config","--no-plugin-dirs","--no-remote-components","--no-playlist","--print-to-file","%(title)s",stage.getChildFile("title.txt").getFullPathName(),"--print-to-file","%(duration)s",stage.getChildFile("duration.txt").getFullPathName(),"--no-simulate","--no-cache-dir","--no-wait-for-video","--no-live-from-start","--no-js-runtimes","--js-runtimes","deno:"+js.getFullPathName(),"--ffmpeg-location",ba_install::videoTool().getFullPathName(),"--newline","--progress","--progress-template","download:PALM_PROGRESS:%(progress._percent_str)s","--match-filter","duration <= 300 & !is_live","--max-filesize","250M","--socket-timeout","15","--retries","2","--format","bv[height<=1080][height>=720]+ba/b[height<=1080][height>=720]","--merge-output-format","mkv","--output",stage.getChildFile("sample.%(ext)s").getFullPathName(),"--","https://www.youtube.com/watch?v="+id};
  bool ok=run(args,log,600000,[&]{if(log.getSize()>2000000)return;auto lines=StringArray::fromLines(log.loadFileAsString());for(int i=lines.size()-1;i>=0;--i){if(lines[i].startsWith("PALM_PROGRESS:")){auto v=lines[i].fromFirstOccurrenceOf(":",false,false).trim();if(v.endsWithChar('%'))percent.store(jlimit(0,99,(int)v.getDoubleValue()));break;}}});
  if(!ok){auto tail=log.loadFileAsString();base.getChildFile("last-error.txt").replaceWithText(tail.substring(std::max(0,tail.length()-12000)));throw std::runtime_error("Download failed - see LOG; try another authorized URL");}
  File result;for(const auto& ext:{"mp4","webm","mkv"}){auto f=stage.getChildFile("sample."+String(ext));if(f.getSize()>1024)result=f;}if(result==File())throw std::runtime_error("No HD video received (720p minimum; max 5 minutes; no livestreams)");check();
  double duration=stage.getChildFile("duration.txt").loadFileAsString().trim().getDoubleValue();if(!std::isfinite(duration)||duration<=0||duration>300)throw std::runtime_error("Cannot determine valid clip duration");
  auto encoded=stage.getChildFile("compact.mp4");auto pass=stage.getChildFile("encode-pass");const int kbps=ba::compactVideoKbps(duration);if(kbps<=0)throw std::runtime_error("Invalid compact bitrate");
  StringArray encode={ff.getFullPathName(),"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",result.getFullPathName(),"-map","0:v:0","-c:v","libx264","-preset","fast","-pix_fmt","yuv420p","-vf","fps=24,scale=trunc(iw/2)*2:trunc(ih/2)*2","-threads","3","-b:v",String(kbps)+"k","-passlogfile",pass.getFullPathName()};
  auto pass1=encode;pass1.addArray({"-pass","1","-an","-f","null",
#if JUCE_MAC
  "/dev/null"
#else
  "NUL"
#endif
  });report("Compressing HD video (pass 1/2)...");percent=-1;if(!run(pass1,log,900000))failWithLog("HD compression pass 1 failed - see LOG");
  auto pass2=encode;pass2.addArray({"-pass","2","-map","0:a:0","-c:a","aac","-b:a","160k","-ac","2","-ar","44100","-movflags","+faststart",encoded.getFullPathName()});report("Compressing HD video (pass 2/2)...");if(!run(pass2,log,900000))failWithLog("HD compression pass 2 failed - see LOG");
  if(encoded.getSize()<1024||encoded.getSize()>=20000000)failWithLog("Compressed clip exceeds 20 MB or is invalid - see LOG");result=encoded;check();report("Checking compact audio and video...");percent=99;
  if(!run({ff.getFullPathName(),"-nostdin","-v","error","-i",result.getFullPathName(),"-t","0.2","-map","0:a:0","-map","0:v:0","-f","null","-"},log,30000))throw std::runtime_error("Downloaded media has invalid audio or video");check();if(target.createDirectory().failed())throw std::runtime_error("Cannot save sample cache");auto f=compact;if(f.existsAsFile())throw std::runtime_error("Compact cache already exists but is invalid");if(!result.moveFileTo(f))throw std::runtime_error("Cannot publish downloaded sample");if(stage.getChildFile("title.txt").existsAsFile())stage.getChildFile("title.txt").copyFileTo(target.getChildFile("title.txt"));{std::lock_guard<std::mutex> l(mu);ready=f;message="HD sample ready // "+String(f.getSize()/1000000.0,2)+" MB";}percent=100;
#else
  (void)id;throw std::runtime_error("Online sampling is currently Windows only");
#endif
 }
};
// Open catalogue lookup. No sample/audio is sent; no API key required.
class OnlineBpmLookup {
public:
 struct Match{String title;double bpm;};
 ~OnlineBpmLookup(){stopping=true;if(worker.joinable())worker.join();}
 std::atomic<bool> active{false};
 std::vector<Match> take(String& error){std::lock_guard<std::mutex> g(mu);error=notice;notice.clear();auto result=std::move(matches);matches.clear();return result;}
 void start(String query){if(active.exchange(true))return;if(worker.joinable())worker.join();try{worker=std::thread([this,query]{std::vector<Match> found;String error;try{
 int networkErrors=0,lastCode=0,deezerCount=0,mbCount=0;
 auto read=[&](const URL& url,size_t limit)->var{if(stopping.load())return {};int code=0;auto opts=URL::InputStreamOptions(URL::ParameterHandling::inAddress).withConnectionTimeoutMs(4500).withNumRedirectsToFollow(2).withExtraHeaders("User-Agent: PALM-Sampling-Engine/0.3.9 (desktop BPM reference)\r\nAccept: application/json\r\n").withStatusCode(&code);auto input=url.createInputStream(opts);if(!input||code!=200){if(code!=404){++networkErrors;lastCode=code;}return {};}MemoryBlock data;input->readIntoMemoryBlock(data,(int)limit);auto parsed=JSON::parse(data.toString());if(parsed.isVoid()||parsed.getProperty("error",var()).isObject()){++networkErrors;lastCode=code;return {};}return parsed;};
 auto safeQuery=query.replaceCharacters("\"\\", "  ").trim();auto split=safeQuery.indexOf(" - ");auto artistHint=split>0?safeQuery.substring(0,split).trim():String();auto titleHint=split>0?safeQuery.substring(split+3).trim():safeQuery;
 auto add=[&](String artist,String title,double bpm,const String& provider){if(title.isEmpty()||!std::isfinite(bpm)||bpm<40||bpm>240)return;auto label=artist.isNotEmpty()?artist+" - "+title:title;for(const auto& m:found)if(m.title.startsWith(label+" [")&&std::abs(m.bpm-bpm)<.1)return;found.push_back({label+" ["+provider+"]",bpm});};
 // Deezer search lists tracks but tempo is only on the detail endpoint.
 auto dzTerms=artistHint.isNotEmpty()?"artist:\""+artistHint+"\" track:\""+titleHint+"\"":safeQuery;
 auto dz=read(URL("https://api.deezer.com/search").withParameter("q",dzTerms).withParameter("limit","10"),512*1024);auto rows=dz.getProperty("data",var());
 if((!rows.isArray()||rows.getArray()->isEmpty())&&artistHint.isNotEmpty()&&!stopping.load()){dz=read(URL("https://api.deezer.com/search").withParameter("q",artistHint+" "+titleHint).withParameter("limit","10"),512*1024);rows=dz.getProperty("data",var());}
 if(auto* arr=rows.getArray()){deezerCount=arr->size();int tried=0;for(const auto& v:*arr){if(stopping.load()||found.size()>=4||tried>=6)break;auto id=v.getProperty("id",var()).toString();if(id.isEmpty()||!id.containsOnly("0123456789"))continue;++tried;auto detail=read(URL("https://api.deezer.com/track/"+id),256*1024);auto title=detail.getProperty("title",v.getProperty("title",var())).toString();auto artist=detail.getProperty("artist",v.getProperty("artist",var())).getProperty("name",var()).toString();auto bpm=detail.getProperty("bpm",var()).toString().getDoubleValue();add(artist,title,bpm,"Deezer");}}
 // Independent fallback for recordings absent from Deezer or without a tempo.
 if(found.empty()&&!stopping.load()){
 auto terms=artistHint.isNotEmpty()?"artist:\""+artistHint+"\" AND recording:\""+titleHint+"\"":"recording:\""+titleHint+"\"";
 auto json=read(URL("https://musicbrainz.org/ws/2/recording").withParameter("query",terms).withParameter("fmt","json").withParameter("limit","10"),512*1024);auto records=json.getProperty("recordings",var());
 if(auto* arr=records.getArray()){mbCount=arr->size();int tried=0;for(const auto& v:*arr){if(stopping.load()||found.size()>=4||tried>=8)break;auto id=v.getProperty("id",var()).toString();auto title=v.getProperty("title",var()).toString();if(id.length()!=36||!id.containsOnly("0123456789abcdef-")||title.isEmpty())continue;++tried;auto credit=v.getProperty("artist-credit",var());String artist;if(auto* ac=credit.getArray())for(const auto& item:*ac)artist+=item.getProperty("name",var()).toString()+item.getProperty("joinphrase",var()).toString();auto features=read(URL("https://acousticbrainz.org/api/v1/"+id+"/low-level"),8*1024*1024);double bpm=features.getProperty("rhythm",var()).getProperty("bpm",var()).toString().getDoubleValue();add(artist,title,bpm,"AcousticBrainz");if(!stopping.load()&&found.size()<4)std::this_thread::sleep_for(std::chrono::milliseconds(1100));}}
 }
 if(found.empty()){auto count=deezerCount+mbCount;if(networkErrors>0)error=String("Catalogue connection/response error (")+(lastCode>0?String("HTTP ")+String(lastCode):String("no response"))+"). "+String(count)+" titles found. WEB SEARCH or retry.";else if(count>0)error=String(count)+" titles found, but no usable BPM. Use WEB SEARCH or enter a reference.";else error="No matching title. Try Artist - Track or WEB SEARCH.";}
 }catch(...){error="Catalogue unavailable. Use WEB SEARCH or enter a BPM.";}{std::lock_guard<std::mutex> g(mu);matches=std::move(found);notice=error;}active=false;});}catch(...){active=false;std::lock_guard<std::mutex> g(mu);notice="Cannot start lookup";}}
private:
 std::mutex mu;String notice;std::vector<Match> matches;std::thread worker;std::atomic<bool> stopping{false};
};
class OnlinePage final:public Component,private Timer {
public:
 std::function<bool(const File&)> onReady;std::function<bool(double,const File&)> onReference;
 OnlinePage(){auto add=[this](Component& c){addAndMakeVisible(c);};for(auto* b:{&download,&back,&cancel,&log,&search,&applyBpm,&openResult,&webSearch})add(*b);add(url);add(query);add(reference);add(allowed);add(results);results.setTextWhenNothingSelected("Catalogue matches (select one)");results.onChange=[this]{int i=results.getSelectedId()-1;if(i>=0&&i<(int)matches.size())reference.setText(String(matches[(size_t)i].bpm,2),false);updateApply();};url.setTextToShowWhenEmpty("https://www.youtube.com/watch?v=...",Colours::grey);query.setTextToShowWhenEmpty("Artist - track",Colours::grey);reference.setTextToShowWhenEmpty("Reference BPM",Colours::grey);reference.setInputRestrictions(7,"0123456789.");reference.onTextChange=[this]{updateApply();};allowed.setButtonText("I have permission to download / sample this media");download.onClick=[this]{if(!allowed.getToggleState()){notice="Confirm permission first.";repaint();return;}auto id=ba::youtubeVideoId(url.getText().trim().toStdString());if(id.empty()){notice="Paste a single valid YouTube video URL.";repaint();return;}notice.clear();pending=File();job.start(String(id));};cancel.onClick=[this]{job.cancel=true;};back.onClick=[this]{setVisible(false);};log.onClick=[] {auto f=ba_install::root().getChildFile("Online-033/last-error.txt");if(f.existsAsFile())f.startAsProcess();};search.onClick=[this]{if(lookup.active.load())return;searchRequested=true;updateApply();auto q=cleanBpmTitle(query.getText());if(q.isEmpty()){notice="Enter a real track title to search, or type a reference BPM manually.";repaint();return;}notice="Searching Deezer / open BPM catalogues...";results.clear(dontSendNotification);matches.clear();reference.clear();discardLookup=false;lookup.start(q.substring(0,250));updateApply();search.setEnabled(false);repaint();};webSearch.onClick=[this]{searchRequested=true;updateApply();auto q=cleanBpmTitle(query.getText());if(q.isEmpty()){notice="Enter an artist / track first";repaint();return;}URL("https://www.google.com/search").withParameter("q",q+" BPM").launchInDefaultBrowser();notice="Enter the BPM found in the browser, then APPLY BPM.";repaint();};applyBpm.onClick=[this]{if(sourceIdentity==File()||!onReference){notice="No current sample / reopen BPM ONLINE";repaint();return;}double b=reference.getText().getDoubleValue();if(!validReference()){notice="Choose a catalogue result or enter a BPM (40-240).";repaint();return;}if(onReference(b,sourceIdentity))setVisible(false);else{notice="Sample changed or busy / retry or reopen BPM ONLINE";repaint();}};openResult.onClick=[this]{consume();};startTimerHz(5);}
 ~OnlinePage()override{stopTimer();}
 void showFor(const String& title,const File& identity,bool bpmMode,double sourceBpm=0){sourceIdentity=identity;isBpm=bpmMode;searchRequested=false;discardLookup=lookup.active.load();String ignored;lookup.take(ignored);matches.clear();results.clear(dontSendNotification);reference.clear();query.setText(title,false);notice=bpmMode?(title.isEmpty()?"No reliable title: enter artist / track manually.":"Current sample: "+String(sourceBpm,2)+" BPM / click SEARCH BPM."):String();for(auto* b:{&download,&cancel,&log,&openResult})b->setVisible(!isBpm);url.setVisible(!isBpm);allowed.setVisible(!isBpm);for(auto* b:{&search,&webSearch})b->setVisible(isBpm);updateApply();query.setVisible(isBpm);reference.setVisible(isBpm);results.setVisible(isBpm);setVisible(true);toFront(false);resized();repaint();}
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));g.setColour(Colour(0xff777777));g.drawRect(getLocalBounds());auto r=getLocalBounds().reduced(18);g.setFont(TerminalLook::mono(19.f));g.setColour(Colour(0xff55ed48));g.drawFittedText(isBpm?"~/ PALM // BPM ONLINE":"~/ PALM // VIDEO DOWNLOADER",r.removeFromTop(30),Justification::centredLeft,1);g.setFont(TerminalLook::mono(12.f));g.setColour(Colours::white);g.drawFittedText(isBpm?"CURRENT SAMPLE | catalogue + manual apply":"720p / 1080p | MP4 < 20 MB | max 5 min",r.removeFromTop(23),Justification::centredLeft,1);r.removeFromTop(isBpm?130:91);auto status=r.removeFromTop(44);g.setColour(Colour(0xff55ed48));auto p=job.percent.load();g.drawFittedText((!isBpm&&p>=0?String(p)+"% | ":String())+(notice.isNotEmpty()?notice:(!isBpm?job.status():String())),status,Justification::centredLeft,3);if(!isBpm){auto bar=r.removeFromTop(6);g.setColour(Colour(0xff333333));g.fillRect(bar);if(p>=0){bar.setWidth(bar.getWidth()*p/100);g.setColour(Colour(0xff55ed48));g.fillRect(bar);}}}
 void resized()override{auto r=getLocalBounds().reduced(18);r.removeFromTop(53);if(isBpm){auto row=r.removeFromTop(32);search.setBounds(row.removeFromRight(125).reduced(2));query.setBounds(row.reduced(2));results.setBounds(r.removeFromTop(32).reduced(2));row=r.removeFromTop(32);applyBpm.setBounds(row.removeFromRight(160).reduced(2));reference.setBounds(row.reduced(2));webSearch.setBounds(r.removeFromTop(32).reduced(2));}else{url.setBounds(r.removeFromTop(28));allowed.setBounds(r.removeFromTop(27));auto buttons=r.removeFromTop(34);for(auto* b:{&download,&cancel,&log,&openResult})b->setBounds(buttons.removeFromLeft(buttons.getWidth()/(b==&download?4:b==&cancel?3:b==&log?2:1)).reduced(2));}back.setBounds(r.removeFromBottom(30));}
private:
 OnlineDownload job;OnlineBpmLookup lookup;std::vector<OnlineBpmLookup::Match> matches;File pending,sourceIdentity;bool discardLookup=false,isBpm=false,searchRequested=false;String notice;TextEditor url,query,reference;ComboBox results;ToggleButton allowed;TextButton download{"IMPORT URL"},back{"BACK TO SAMPLER"},cancel{"CANCEL"},log{"LOG"},search{"SEARCH BPM"},applyBpm{"APPLY BPM"},openResult{"LOAD SAMPLE"},webSearch{"WEB SEARCH (FALLBACK)"};
 bool validReference()const{auto t=reference.getText().trim();int dots=0;for(int i=0;i<t.length();++i)if(t[i]=='.')++dots;double b=t.getDoubleValue();return t.isNotEmpty()&&t.containsOnly("0123456789.")&&dots<=1&&std::isfinite(b)&&b>=40&&b<=240;}
 void updateApply(){applyBpm.setVisible(isBpm&&searchRequested);applyBpm.setEnabled(isBpm&&searchRequested&&!lookup.active.load()&&validReference()&&sourceIdentity!=File());}
 void consume(){if(pending.existsAsFile()&&onReady&&onReady(pending)){pending=File();setVisible(false);}}
 void timerCallback()override{auto f=job.take();if(f.existsAsFile()){pending=f;if(isShowing()&&!isBpm)consume();}if(!isShowing())return;if(!lookup.active.load()){String error;auto found=lookup.take(error);if(discardLookup){discardLookup=false;}else if(isBpm&&!found.empty()){matches=std::move(found);results.clear(dontSendNotification);int id=1;for(const auto& v:matches)results.addItem(v.title+" / "+String(v.bpm,2)+" BPM",id++);results.setSelectedId(1,dontSendNotification);reference.setText(String(matches.front().bpm,2),false);notice="Reference found. Check title/version and source, then APPLY BPM.";}else if(isBpm&&error.isNotEmpty())notice=error;}updateApply();search.setEnabled(!lookup.active.load());download.setEnabled(!job.active.load());cancel.setEnabled(job.active.load());openResult.setEnabled(pending.existsAsFile());repaint();}
};

class Editor final:public AudioProcessorEditor,public FileDragAndDropTarget,private Timer {
public:
 explicit Editor(Processor& p):AudioProcessorEditor(&p),proc(p),firstLaunch(p.engines){setLookAndFeel(&terminal);setWantsKeyboardFocus(false);setMouseClickGrabsKeyboardFocus(false);
  auto button=[&](TextButton& b,String t,std::function<void()> fn){b.setButtonText(t);b.setWantsKeyboardFocus(false);b.setMouseClickGrabsKeyboardFocus(false);b.onClick=std::move(fn);addAndMakeVisible(b);};
  button(sourcePlay,"PLAY SAMPLE",[this]{proc.toggleSource();});button(sourceRestart,"RESTART",[this]{proc.restartSource();setFollow(false);viewStart=0;invalidateWave();});sourcePlay.setColour(TextButton::buttonColourId,Colour(0xff255b25));sourcePlay.setTooltip("Play or pause original sample. Space belongs to FL Studio; incoming MIDI notes take priority.");sourceRestart.setTooltip("Return to the start, preserving play/pause state.");for(auto* b:{&sourcePlay,&sourceRestart}){b->setWantsKeyboardFocus(false);b->setMouseClickGrabsKeyboardFocus(false);b->setEnabled(false);}
  button(open,"OPEN",[this]{chooseMedia();});button(onlineButton,"VIDEO DOWNLOADER",[this]{onlinePage.showFor({},File(),false);});button(bpmOnline,"BPM ANALYSE",[this]{if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())onlinePage.showFor(snap.bpmQuery,snap.identity,true,snap.state.bpm);else proc.reanalyseTempo();});bpmOnline.setTooltip("Analyse actual audio locally (including downloaded media). Shift-click: optional catalogue lookup.");bpmOnline.setEnabled(false);onlineButton.setTooltip("Import authorised audio/video from YouTube");onlinePage.onReady=[this](const File& f){if(proc.isImportBusy()||proc.engines.running())return false;openMedia(f);return true;};onlinePage.onReference=[this](double value,const File& identity){return proc.applyReference(value,identity);};open.setTooltip("Open a file or drag audio/video directly onto this plugin");
  button(find,"FIND SAMPLES",[this]{auto m=static_cast<ba::Mode>(mode.getSelectedId()-1);proc.generate(m,count.getText().getIntValue(),step.getText().getDoubleValue(),variation.getValue()/100.);});
  button(undo,"UNDO",[this]{proc.edit([](auto&s){s.undo();});});button(redo,"REDO",[this]{proc.edit([](auto&s){s.redo();});});button(half,"/2",[this]{proc.edit([](auto&s){s.setTempo(s.state().bpm/2);});});button(doubleB,"x2",[this]{proc.edit([](auto&s){s.setTempo(s.state().bpm*2);});});button(sync,"SYNC",[this]{proc.edit([](auto&s){s.setSync(!s.state().sync);});});for(auto name:{"CONTINUOUS","GATE","ONE SHOT","SLICE GATE"})playMode.addItem(name,playMode.getNumItems()+1);playMode.setSelectedId(1);playMode.onChange=[this]{auto m=static_cast<ba::Playback>(playMode.getSelectedId()-1);proc.edit([m](auto&s){s.setPlayback(m);});};addAndMakeVisible(playMode);
  button(mono,"MONO",[this]{proc.edit([](auto&s){s.setMono(!s.state().mono);});});button(snapButton,"SNAP",[this]{proc.edit([](auto&s){s.setSnap(!s.state().snap);});});button(zoomOut,"- ZOOM",[this]{changeZoom(.5);});button(zoomIn,"+ ZOOM",[this]{changeZoom(2);});snapButton.setTooltip("Snap manual cuts to the selected beat subdivision. Automatic cuts always snap. Alt-click waveform sets first beat; drag a pad marker to move it on-grid.");button(audition,"AUDITION",[this]{if(selected>=0&&selected<(int)snap.state.chops.size())proc.preview=selected;});audition.setTooltip("Explicitly preview the selected pad. Selecting or moving a pad never triggers audio.");button(stemImport,"AI STEMS",[this]{if(snap.stemBusy)proc.cancelStems();else if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())chooseStems();else if(proc.engines.running())proc.engines.cancel();else if(!ba_install::aiReady())proc.engines.start(true);else {proc.engines.clear();proc.importStems(File(),true);}});stemImport.setTooltip("Install AI if missing; separate locally once ready. Shift-click to import existing WAV stems.");
  button(engineMenu,"ENGINES",[this]{showEngines();});engineMenu.setTooltip("Install or repair the optional AI and video engines; select CPU/GPU mode.");const char* stemNames[]={"VOCALS","MELODY","BASS","DRUMS"};for(int i=0;i<4;++i){button(stemButtons[i],stemNames[i],[this,i]{proc.toggleStem(i,ModifierKeys::getCurrentModifiersRealtime().isShiftDown());});auto& f=stemFaders[i];f.setSliderStyle(Slider::LinearBar);f.setRange(0,150,1);f.setValue(100,dontSendNotification);f.setTextValueSuffix(" %");f.setDoubleClickReturnValue(true,100);f.setName(String(stemNames[i])+" volume");f.setTooltip(String(stemNames[i])+" volume: 0-150%; double-click resets to 100%. Boost can clip.");f.setColour(Slider::trackColourId,Colour(0xff255b25));f.onValueChange=[this,i]{proc.setStemLevel(i,(float)(stemFaders[i].getValue()/100.));};f.setEnabled(false);addAndMakeVisible(f);}
  for(auto t:{"Find","Slicer","Random","Transient"})mode.addItem(t,mode.getNumItems()+1);mode.setSelectedId(1);addAndMakeVisible(mode);
  for(auto t:{"16","32","64","128","256","512","1024"})count.addItem(t,count.getNumItems()+1);count.setSelectedId(2);addAndMakeVisible(count);
  for(auto t:{"0.0625","0.125","0.25","0.5","1","2","4","8","16"})step.addItem(t,step.getNumItems()+1);step.setSelectedId(5);step.setTooltip("Beat subdivision: 1 = one beat. All automatic cuts stay on this grid.");step.onChange=[this]{invalidateWave();};addAndMakeVisible(step);
  for(int i=0;i<8;++i)bank.addItem("Bank "+String(i+1),i+1);bank.setSelectedId(1);bank.onChange=[this]{int b=bank.getSelectedId()-1;page=0;selected=b*128;pages.setSelectedId(1,dontSendNotification);proc.edit([b](auto&s){s.setBank(b);});};addAndMakeVisible(bank);
  for(int i=0;i<8;++i)pages.addItem("Notes "+String(i*16)+"-"+String(i*16+15),i+1);pages.setSelectedId(1);pages.onChange=[this]{page=pages.getSelectedId()-1;selected=snap.state.bank*128+page*16;updatePads();};addAndMakeVisible(pages);
  bpm.setFont(TerminalLook::mono(14.f));bpm.setInputRestrictions(7,"0123456789.");bpm.onReturnKey=[this]{double v=bpm.getText().getDoubleValue();proc.edit([v](auto&s){s.setTempo(v);});bpm.giveAwayKeyboardFocus();};addAndMakeVisible(bpm);variation.setRange(0,100,1);variation.setValue(65);variation.setSliderStyle(Slider::LinearHorizontal);variation.setTextBoxStyle(Slider::TextBoxRight,false,36,20);variation.setTooltip("Auto Cut variation / diversity (0-100)");addAndMakeVisible(variation);
  for(int i=0;i<16;++i){pads[i]=std::make_unique<TextButton>();pads[i]->getProperties().set("palmPad",true);button(*pads[i],String(i+1),[this,i]{selected=snap.state.bank*128+page*16+i;if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())proc.preview=selected;updatePads();});}
  button(videoFull,"FULL VIDEO",[this]{setVideoOnly(!videoOnly);});button(videoDetach,"DETACH",[this]{toggleDetached();});videoDetach.setTooltip("Open a separate video window for OBS / TikTok. Right-click the video for clean capture, aspect ratio, always-on-top and fullscreen.");videoDetach.setEnabled(false);button(videoQuality,"HQ NEXT",[this]{originalQuality=!originalQuality;videoQuality.setButtonText(originalQuality?"HQ NEXT":"LIGHT NEXT");});videoQuality.setTooltip("Next import: original-size high-quality JPEG or lighter 960px preview");
  button(gridAuto,"GRID AUTO",[this]{if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())proc.reanalyseTempo();else proc.edit([](auto&s){s.resetGrid();});});gridAuto.setTooltip("Restore detected grid. Shift-click: reanalyse BPM with the new detector, keeping chop positions (resets edit history). Find Samples regenerates cues.");
  button(pitchReset,"RESET",[this]{if(pitch.isEnabled())pitch.setValue(0,sendNotificationSync);});
  pitch.setRange(-24,24,1);pitch.setSliderStyle(Slider::LinearHorizontal);pitch.setTextBoxStyle(Slider::TextBoxRight,false,65,24);pitch.setTextValueSuffix(" st");pitch.setName("Pitch in semitones");pitch.setTooltip("Manual pitch independent of BPM; applies to next triggered note");pitch.setDoubleClickReturnValue(true,0);pitch.onValueChange=[this]{proc.editPitch(selected,pitch.getValue(),true);snap.state.globalPitch=pitch.getValue();};addAndMakeVisible(pitch);
  button(follow,"FOLLOW ON",[this]{setFollow(!followEnabled);});follow.setTooltip("Continuously scroll grid and waveform with playback. Shift-wheel pans and pauses follow; click FOLLOW to resume.");setFollow(true);
  find.setColour(TextButton::buttonColourId,Colour(0xff151515));open.setColour(TextButton::buttonColourId,Colour(0xff151515));
  addChildComponent(onlinePage);addChildComponent(firstLaunch);setResizable(true,true);setResizeLimits(680,480,1320,900);auto dims=proc.rememberedEditorSize();setSize(dims[0],dims[1]);rememberSize=true;if(!ba_install::allReady()||proc.engines.running())firstLaunch.show();startTimerHz(48);
 }
 ~Editor() override {stopTimer();chooser.reset();setLookAndFeel(nullptr);}
 bool isInterestedInFileDrag(const StringArray& files) override {return !proc.isImportBusy()&&files.size()==1&&isMediaFile(File(files[0]));}
 void fileDragEnter(const StringArray& files,int,int) override {dropHover=isInterestedInFileDrag(files);repaint();}
 void fileDragExit(const StringArray&) override {dropHover=false;repaint();}
 void filesDropped(const StringArray& files,int,int) override {dropHover=false;if(isInterestedInFileDrag(files))openMedia(File(files[0]));repaint();}
 void paintOverChildren(Graphics& g) override {if(dropHover){g.setColour(Colour(0xc0182926));g.fillRect(getLocalBounds());g.setColour(Colour(0xff55ed48));g.drawRoundedRectangle(getLocalBounds().reduced(5).toFloat(),6.f,2.f);g.setFont(FontOptions(20.f,Font::bold));g.drawText("DROP AUDIO / VIDEO",getLocalBounds(),Justification::centred);}}
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));if(videoOnly){if(frame.isValid())g.drawImageWithin(frame,0,0,getWidth(),getHeight(),RectanglePlacement::centred);return;}g.setColour(Colours::white);auto head=area(ba::ui::Title);auto palm=head.removeFromLeft(29);palmMark(g,palm.toFloat().reduced(2),Colours::white);head.removeFromLeft(5);auto titleFont=TerminalLook::mono(getWidth()<850?16.f:23.f);const String fullTitle="~/> PALM SAMPLING ENGINE";const String visibleTitle=String("~/> ")+String("PALM SAMPLING ENGINE").substring(0,titleFrame.characters);const float available=(float)std::max(1,head.getWidth()-9);const float fullWidth=titleFont.getStringWidthFloat(fullTitle);if(fullWidth>available)titleFont=titleFont.withHeight(titleFont.getHeight()*available/fullWidth);g.setFont(titleFont);g.drawText(visibleTitle,head,Justification::centredLeft,false);if(titleFrame.cursor){g.setColour(Colour(0xff55ed48));const int caretX=std::min(head.getRight()-5,head.getX()+(int)std::ceil(titleFont.getStringWidthFloat(visibleTitle))+3);g.fillRect(caretX,head.getCentreY()-7,5,14);}g.setColour(Colour(0xffbcbcbc));g.setFont(TerminalLook::mono(11.f));if(getHeight()>=550){g.drawText("v0.4.0 BETA  //  TERMINAL MONO",getWidth()-230,head.getY(),215,head.getHeight(),Justification::centredRight);g.setColour(Colour(0xff777777));g.drawHorizontalLine(head.getBottom()+3,12.f,(float)getWidth()-12);}g.setColour(Colours::white);g.setFont(TerminalLook::mono(12.f));g.drawFittedText(snap.filename,area(ba::ui::FileName),Justification::centredLeft,1);
  if(g.clipRegionIntersects(videoRect)){g.setColour(Colour(0xff080808));g.fillRoundedRectangle(videoRect.toFloat(),6);if(detachedVisible()&&snap.video){g.setColour(Colour(0xff55ed48));g.drawFittedText("VIDEO DETACHED",videoRect.reduced(6),Justification::centred,1);}else if(frame.isValid()&&snap.video)g.drawImageWithin(frame,videoRect.getX(),videoRect.getY(),videoRect.getWidth(),videoRect.getHeight(),RectanglePlacement::centred);else if(!snap.video&&shownVideoProgress>=0&&shownVideoProgress<100){auto bounds=videoRect.reduced(14);auto center=bounds.getCentreY();g.setColour(Colours::white);g.drawFittedText("BUILDING VIDEO CACHE",bounds.withY(center-29).withHeight(20),Justification::centred,1);g.setColour(Colour(0xff55ed48));g.drawFittedText(String(shownVideoProgress)+"%",bounds.withY(center-7).withHeight(24),Justification::centred,1);auto bar=bounds.withY(center+21).withHeight(4);g.setColour(Colour(0xff333333));g.fillRect(bar);bar.setWidth(bar.getWidth()*shownVideoProgress/100);g.setColour(Colour(0xff55ed48));g.fillRect(bar);}else{g.setColour(Colour(0xff909090));g.drawText(snap.video?"VIDEO PREVIEW":snap.busy?"Import / analysis...":snap.duration>0?"AUDIO SAMPLE":"DROP AUDIO / VIDEO HERE",videoRect,Justification::centred);}}
  if(g.clipRegionIntersects(waveRect)){
   Graphics::ScopedSaveState clip(g);g.reduceClipRegion(waveRect);
   const int w=waveRect.getWidth(),h=waveRect.getHeight();const double span=viewSpan();
   if(w>0&&h>0){
    if(!waveCache.isValid()||waveCache.getWidth()!=3*w||waveCache.getHeight()!=h||waveCacheSpan!=span||!ba::ui::cacheCovers(viewStart,waveCacheLeft,span,w)){
     if(!waveCache.isValid()||waveCache.getWidth()!=3*w||waveCache.getHeight()!=h)waveCache=Image(Image::RGB,3*w,h,true);
     waveCacheLeft=ba::ui::cacheStart(viewStart,span);waveCacheSpan=span;
     Graphics wg(waveCache);paintWaveBase(wg,juce::Rectangle<int>(0,0,3*w,h),waveCacheLeft,3*span);
    }
    g.drawImageAt(waveCache,waveRect.getX()-ba::ui::cacheOffset(viewStart,waveCacheLeft,span,w),waveRect.getY());
   }
   if(snap.duration>0){
    paintPadMarkers(g);
    double t=cursorTime,left=viewStart,span=viewSpan();if(t>=left&&t<=left+span){int x=this->cursorX(t);g.setColour(Colour(0xff56f448));g.fillRect(x-1,waveRect.getY(),2,waveRect.getHeight());Path tip;tip.addTriangle((float)x-4,(float)waveRect.getY(),(float)x+5,(float)waveRect.getY(),(float)x,(float)waveRect.getY()+7);g.fillPath(tip);}
   }
  }
  g.setColour(Colour(0xff777777));g.drawRect(videoRect,1);g.drawRect(waveRect,1);g.setColour(Colour(0xffc4c4c4));g.setFont(TerminalLook::mono(12.f));
  g.drawText("SOURCE BPM",area(ba::ui::TempoLabel),Justification::centredLeft);g.drawText("PITCH",area(ba::ui::PitchScope),Justification::centredLeft);
  g.drawFittedText("HOST "+String(proc.hostBpm.load(),1)+" BPM",area(ba::ui::HostLabel),Justification::centredRight,1);
  g.drawText("MODE / COUNT / STEP",area(ba::ui::CutsLabel),Justification::centredLeft);
  String tempoLabel=String(snap.state.adaptive?"LIVE GRID":"FIXED GRID")+" | BPM "+String(snap.state.bpm,2);if(snap.state.adaptive&&snap.beats.size()>1){double t=cursorTime>=0?cursorTime:snap.beats.front();auto it=std::upper_bound(snap.beats.begin(),snap.beats.end(),t);size_t k=it==snap.beats.begin()?0:std::min(snap.beats.size()-2,size_t(it-snap.beats.begin()-1));tempoLabel+=" | LOCAL "+String(60./(snap.beats[k+1]-snap.beats[k]),1);}tempoLabel+=" | confidence "+String(snap.confidence*100,0)+"%";g.drawFittedText(tempoLabel,waveLabelText(),Justification::centredLeft,1);
  g.drawText("SAMPLE PADS",area(ba::ui::BankLabel),Justification::centredLeft);
  auto footer=area(ba::ui::Status);footer.removeFromRight(268);g.drawFittedText("> "+(engineMessage.isNotEmpty()?engineMessage:snap.status),footer,Justification::centredLeft,1);if(shownEngineProgress>=0){auto bar=footer.removeFromBottom(3);g.setColour(Colour(0xff30383a));g.fillRect(bar);g.setColour(Colour(0xff55ed48));bar.setWidth(bar.getWidth()*jlimit(0,100,shownEngineProgress)/100);g.fillRect(bar);}
 }
 void paintWaveBase(Graphics& g,juce::Rectangle<int> bounds,double left,double span){
  g.setColour(Colour(0xff090909));g.fillRect(bounds);if(snap.duration>0){
  Graphics::ScopedSaveState clip(g);g.reduceClipRegion(bounds);auto timeX=[&](double t){return (float)(bounds.getX()+bounds.getWidth()*(t-left)/span);};
  // Grid labels are relative to the chosen first beat, not inferred downbeats.
  double beat=60/snap.state.bpm;double grid=std::clamp(step.getText().getDoubleValue(),.0625,1.);double spacing=bounds.getWidth()*grid*beat/span;int skip=1;while(spacing*skip<9&&skip<1024)skip*=2;double visibleGrid=grid*skip;long long first=(long long)std::ceil(ba::beatIndex(left,snap.state,snap.beats)/visibleGrid);for(long long k=first;k<first+3000;++k){double b=k*visibleGrid;double t=ba::beatTime(b,snap.state,snap.beats);if(t>std::min(left+span,snap.duration))break;bool whole=std::abs(b-std::round(b))<.00001;bool bar=whole&&((long long)std::llround(b)%4==0);int x=(int)timeX(t);g.setColour(Colour(bar?0xff777777:whole?0xff484848:0xff242424));g.drawVerticalLine(x,(float)bounds.getY(),(float)bounds.getBottom());if(bar&&bounds.getWidth()*beat*4/span>=30){g.setColour(Colour(0xffbbbbbb));g.setFont(TerminalLook::mono(10.f));g.drawText(String((int)std::llround(b/4)+1),x+2,bounds.getY(),30,12,Justification::centredLeft);}}
  const int n=(int)snap.overview.size();int i0=std::clamp((int)std::floor(left*n/snap.duration),0,n),i1=std::clamp((int)std::ceil((left+span)*n/snap.duration)+1,0,n);for(int i=i0;i<i1;++i){double t=snap.duration*i/(double)snap.overview.size();if(t<left||t>left+span)continue;float x=timeX(t),h=std::min(1.f,snap.overview[i])*bounds.getHeight()*.42f;Colour c(0xffbdbdbd);g.setColour(c);g.drawLine(x,bounds.getCentreY()-h,x,bounds.getCentreY()+h,std::max(1.f,(float)(bounds.getWidth()*snap.duration/(span*snap.overview.size()))));}

}
 }
 void paintPadMarkers(Graphics& g){
  Graphics::ScopedSaveState clip(g);g.reduceClipRegion(waveRect);
  const float top=(float)waveRect.getY()+14.f,bottom=(float)waveRect.getBottom()-4.f;
  auto draw=[&](int i,const ba::Chop& c,bool chosen){if(c.end<=c.start)return;const float x=timeX(c.start),z=timeX(c.end);if(z<waveRect.getX()||x>waveRect.getRight())return;const auto colour=padColour(i);auto region=juce::Rectangle<float>(x,top,z-x,std::max(0.f,bottom-top));g.setColour(colour.withAlpha(chosen?.26f:.14f));g.fillRect(region);g.setColour(colour.withAlpha(chosen?1.f:.85f));g.fillRect(x,top,std::max(1.f,z-x),chosen?5.f:3.f);g.drawVerticalLine((int)x,top,bottom);g.drawVerticalLine((int)z,top,bottom);g.drawLine(x,bottom,z,bottom,chosen?2.f:1.f);};
  for(int i=0;i<(int)snap.state.chops.size();++i)if(i!=selected)draw(i,snap.state.chops[i],false);
  if(selected>=0&&selected<(int)snap.state.chops.size())draw(selected,dragging?dragChop:snap.state.chops[selected],true);
  // The actual MIDI-triggered voice can extend beyond the automatic chop in continuous/gate modes.
  // Do not predict future note-offs; paint only the source interval actually traversed.
  if(shownPlayback.pad>=0&&shownPlayback.origin>=0&&shownPlayback.position>=0){auto range=ba::ui::playedRange(shownPlayback.origin,shownPlayback.position,snap.duration);float x=timeX(range[0]),z=timeX(range[1]);if(z>=waveRect.getX()&&x<=waveRect.getRight()){auto colour=padColour(shownPlayback.pad);g.setColour(colour.withAlpha(shownPlayback.active?.40f:.24f));g.fillRect(x,top,std::max(1.f,z-x),std::max(0.f,bottom-top));g.setColour(colour);g.fillRect(x,bottom-4.f,std::max(1.f,z-x),4.f);}}
 }

 void invalidateWave(){waveCache=Image();repaint(waveRect);}
 juce::Rectangle<int> area(ba::ui::Id id) const {auto r=geometry[id];return {r.x,r.y,r.w,r.h};}
 juce::Rectangle<int> waveLabelText() const {auto r=area(ba::ui::WaveLabel);r.removeFromRight(94);return r;}
 void resized()override{
  if(rememberSize)proc.rememberEditorSize(getWidth(),getHeight());
  geometry=ba::ui::layout(getWidth(),getHeight());waveCache=Image();
  auto place=[&](Component& c,ba::ui::Id id){c.setBounds(area(id));};
  place(videoFull,ba::ui::VideoFull);place(videoDetach,ba::ui::VideoDetach);place(videoQuality,ba::ui::VideoQuality);place(gridAuto,ba::ui::GridAuto);place(bpmOnline,ba::ui::BpmOnline);place(pitchReset,ba::ui::PitchReset);place(pitch,ba::ui::Pitch);place(open,ba::ui::Open);place(undo,ba::ui::Undo);place(redo,ba::ui::Redo);place(audition,ba::ui::Audition);
  videoRect=area(ba::ui::Video);waveRect=area(ba::ui::Wave);auto label=area(ba::ui::WaveLabel);follow.setBounds(label.removeFromRight(88));lastCursorX=-1;
  place(bpm,ba::ui::Bpm);place(half,ba::ui::Half);place(doubleB,ba::ui::Double);place(sync,ba::ui::Sync);place(playMode,ba::ui::Gate);place(mono,ba::ui::Mono);place(snapButton,ba::ui::Snap);place(zoomOut,ba::ui::ZoomOut);place(zoomIn,ba::ui::ZoomIn);
  place(mode,ba::ui::Mode);place(count,ba::ui::Count);place(step,ba::ui::Step);place(find,ba::ui::Find);place(variation,ba::ui::Variation);
  auto statusButtons=area(ba::ui::Status);engineMenu.setBounds(statusButtons.removeFromRight(104));statusButtons.removeFromRight(4);onlineButton.setBounds(statusButtons.removeFromRight(154));place(stemImport,ba::ui::StemImport);place(stemButtons[0],ba::ui::Vocals);place(stemButtons[1],ba::ui::Melody);place(stemButtons[2],ba::ui::Bass);place(stemButtons[3],ba::ui::Drums);for(int i=0;i<4;++i)place(stemFaders[i],static_cast<ba::ui::Id>(ba::ui::StemGain0+i));
  place(bank,ba::ui::Bank);place(pages,ba::ui::Pages);place(sourcePlay,ba::ui::SourcePlay);place(sourceRestart,ba::ui::SourceRestart);
  for(int i=0;i<16;++i)if(pads[i])place(*pads[i],static_cast<ba::ui::Id>(ba::ui::Pad0+i));if(videoOnly)videoFull.setBounds(getWidth()-116,8,108,28);firstLaunch.setBounds(getLocalBounds().withSizeKeepingCentre(std::min(570,getWidth()-32),330));onlinePage.setBounds(getLocalBounds().withSizeKeepingCentre(std::min(650,getWidth()-32),448));
 }
 double viewSpan()const{return std::max(.001,snap.duration/zoom);}
 float timeX(double t)const{return (float)(waveRect.getX()+waveRect.getWidth()*(t-viewStart)/viewSpan());}
 double mouseTime(int x)const{return std::clamp(viewStart+(x-waveRect.getX())*viewSpan()/std::max(1,waveRect.getWidth()),0.,snap.duration);}
 double cutTime(double t)const{return snap.state.snap?std::clamp(ba::snapGrid(t,snap.state,snap.beats,step.getText().getDoubleValue()),0.,snap.duration):t;}
 int cursorX(double pos) const {if(!std::isfinite(pos)||pos<0||pos<viewStart||pos>viewStart+viewSpan()||waveRect.isEmpty())return -1;return std::clamp((int)timeX(pos),waveRect.getX(),waveRect.getRight()-1);}
 void repaintCursor(int x){if(x>=0)repaint(juce::Rectangle<int>(x-6,waveRect.getY(),13,waveRect.getHeight()).getIntersection(waveRect));}
 void setFollow(bool on){followEnabled=on;follow.setButtonText(on?"FOLLOW ON":"FOLLOW OFF");follow.setColour(TextButton::buttonColourId,Colour(on?0xff255b25:0xff161616));if(on&&snap.duration>0&&cursorTime>=0){viewStart=ba::ui::followStart(viewStart,viewSpan(),snap.duration,cursorTime);repaint(waveRect);}}
 void changeZoom(double factor){if(snap.duration<=0)return;double center=followEnabled&&cursorTime>=0?cursorTime:viewStart+viewSpan()/2;zoom=std::clamp(zoom*factor,1.,64.);viewStart=std::clamp(center-viewSpan()/2,0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}
 void mouseWheelMove(const MouseEvent& e,const MouseWheelDetails& d)override{if(videoOnly||!waveRect.contains(e.getPosition())||snap.duration<=0)return;if(e.mods.isShiftDown()||std::abs(d.deltaX)>std::abs(d.deltaY)){setFollow(false);double delta=std::abs(d.deltaX)>std::abs(d.deltaY)?d.deltaX:d.deltaY;viewStart=std::clamp(viewStart-delta*viewSpan(),0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}else changeZoom(d.deltaY>0?1.5:1./1.5);}
 void mouseDown(const MouseEvent& e)override{
  if(videoOnly||!waveRect.contains(e.getPosition())||snap.duration<=0||snap.busy||e.mods.isPopupMenu())return;
  double t=mouseTime(e.x);if(e.mods.isAltDown()){proc.edit([t](auto&s){s.setPhase(t);});return;}
  int best=-1;double distance=7.;for(int i=0;i<(int)snap.state.chops.size();++i){const auto& c=snap.state.chops[i];if(c.end<=c.start)continue;double d=std::abs(timeX(c.start)-e.x);if(d<distance){best=i;distance=d;}}
  if(best<0){navDrag=true;navStartX=e.x;navStartView=viewStart;navTime=t;return;}
  selected=best;int b=best/128;page=(best%128)/16;pages.setSelectedId(page+1,dontSendNotification);
  if(snap.state.bank!=b){proc.edit([b](auto&s){if(s.state().bank!=b)s.setBank(b);});snap.state.bank=b;bank.setSelectedId(b+1,dontSendNotification);}
  dragPad=snap.state.chops[best].locked?-1:best;dragAnchor=t;dragChop=snap.state.chops[best];dragOriginal=dragChop;updatePads();
 }
 void mouseDrag(const MouseEvent& e)override{if(navDrag){if(e.mouseWasDraggedSinceMouseDown()){setFollow(false);viewStart=std::clamp(navStartView-(e.x-navStartX)*viewSpan()/std::max(1,waveRect.getWidth()),0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}return;}if(dragPad<0||!e.mouseWasDraggedSinceMouseDown())return;dragging=true;double dest=dragOriginal.start+mouseTime(e.x)-dragAnchor;ba::Chop next;if(ba::planPadMove(snap.state,snap.beats,snap.duration,dragPad,dest,step.getText().getDoubleValue(),next))dragChop=next;repaint(waveRect);}
 void mouseUp(const MouseEvent& e)override{if(navDrag){navDrag=false;if(!e.mouseWasDraggedSinceMouseDown()){setFollow(false);proc.seekSource(navTime);}return;}if(dragging&&dragPad>=0){int i=dragPad;double t=dragChop.start,sub=step.getText().getDoubleValue();if(std::abs(t-dragOriginal.start)>1e-8)proc.edit([i,t,sub](auto&s){s.moveOnGrid(i,t,sub);});}dragging=false;dragPad=-1;repaint(waveRect);}

 bool keyPressed(const KeyPress& k)override{if(k.getKeyCode()==KeyPress::escapeKey&&videoOnly){setVideoOnly(false);return true;}if(k.getModifiers().isCtrlDown()&&(k.getKeyCode()=='Z'||k.getKeyCode()=='z')){proc.edit([&](auto&s){if(k.getModifiers().isShiftDown())s.redo();else s.undo();});return true;}if(k.getModifiers().isCtrlDown()&&(k.getKeyCode()=='Y'||k.getKeyCode()=='y')){proc.edit([](auto&s){s.redo();});return true;}return false;}
private:
 static bool isMediaFile(const File& f){return f.existsAsFile()&&f.hasFileExtension("wav;mp3;flac;aiff;aif;m4a;mp4;mov;mkv;avi;webm;m4v;ogg");}
 bool detachedVisible()const{return proc.detachedWindow&&proc.detachedWindow->isDetached();}
 void toggleDetached(){if(detachedVisible()){proc.detachedWindow->closeButtonPressed();}else if(snap.video){proc.refreshVideoFeed();if(!proc.detachedWindow)proc.detachedWindow=std::make_shared<DetachedVideo>(proc.videoFeed);proc.detachedWindow->showVideo(frame);}syncDetachedButton();}
 void syncDetachedButton(){bool visible=detachedVisible();if(visible!=wasDetached){wasDetached=visible;loader.clear();videoDetach.setButtonText(visible?"REATTACH":"DETACH");repaint(videoRect);}videoDetach.setEnabled(snap.video||visible);}
 void setVideoOnly(bool value){if(value&&detachedVisible()){proc.detachedWindow->closeButtonPressed();syncDetachedButton();}videoOnly=value;for(int i=0;i<getNumChildComponents();++i){auto* c=getChildComponent(i);if(c!=&videoFull&&c!=&firstLaunch&&c!=&onlinePage)c->setVisible(!value);if((c==&firstLaunch||c==&onlinePage)&&value)c->setVisible(false);}videoFull.setButtonText(value?"EXIT VIDEO":"FULL VIDEO");resized();if(value)grabKeyboardFocus();repaint();}
 void showEngines(){PopupMenu m;bool active=proc.engines.running();m.addItem(11,"First launch / Install all engines",!snap.stemBusy);m.addItem(1,ba_install::aiReady()?"Repair AI engine (verified model)":"Install AI engine (90.6 MB model)",!active&&!snap.stemBusy);m.addItem(2,ba_install::videoTool().existsAsFile()?"Repair video engine":"Install video engine",!active&&!snap.stemBusy);m.addItem(3,"Cancel installation",active);m.addSeparator();m.addItem(4,"Automatic GPU / CPU fallback",!active&&!snap.stemBusy&&ba_install::aiReady(),!ba_install::nativeDir().getChildFile("CPU_ONLY.txt").existsAsFile());m.addItem(5,"CPU only",!active&&!snap.stemBusy&&ba_install::aiReady(),ba_install::nativeDir().getChildFile("CPU_ONLY.txt").existsAsFile());m.addItem(8,"Internal native AI (experimental)",!active&&!snap.stemBusy,!ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").existsAsFile());m.addItem(9,"Isolated AI (safer)",!active&&!snap.stemBusy,ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").existsAsFile());m.addItem(10,"Import FL Studio stems (four WAV files)",!active&&!snap.stemBusy&&!snap.busy&&snap.duration>0);m.addItem(6,"Open engine folder");m.addItem(7,"Clear installation message",!active);Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&engineMenu),[safe](int r){if(safe.getComponent()==nullptr)return;auto& p=safe->proc;if(r==11)safe->firstLaunch.show();else if(r==1)p.engines.start(true);else if(r==2)p.engines.start(false);else if(r==3)p.engines.cancel();else if(r==4)ba_install::nativeDir().getChildFile("CPU_ONLY.txt").deleteFile();else if(r==5)ba_install::nativeDir().getChildFile("CPU_ONLY.txt").create();else if(r==8)ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").deleteFile();else if(r==9)ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").create();else if(r==10)safe->chooseStems();else if(r==6){auto f=ba_install::root();f.createDirectory();f.startAsProcess();}else if(r==7)p.engines.clear();});}
 void openMedia(const File& f){pendingVideo=File();proc.engines.clear();if(f.hasFileExtension("mp4;mov;mkv;avi;webm;m4v")&&!ba_install::videoTool().existsAsFile()&&ba_install::assets().getChildFile("video/ffmpeg.exe").existsAsFile()){pendingVideo=f;pendingVideoQuality=originalQuality;if(!proc.engines.running())proc.engines.start(false);return;}proc.load(f,{},originalQuality);}
 void chooseMedia(){
  chooser=std::make_unique<FileChooser>("Choose audio or video",File(),"*.wav;*.mp3;*.flac;*.aiff;*.m4a;*.mp4;*.mov;*.mkv;*.avi;*.webm");
  const Component::SafePointer<Editor> safe(this);
  chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
   [safe](const FileChooser& f){if(safe.getComponent()!=nullptr && f.getResult().existsAsFile())safe->openMedia(f.getResult());});
 }
 void chooseStems(){
  chooser=std::make_unique<FileChooser>("Folder with vocals / other / bass / drums WAV files",File());
  const Component::SafePointer<Editor> safe(this);
  chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories,
   [safe](const FileChooser& f){if(safe.getComponent()!=nullptr && f.getResult().isDirectory())safe->proc.importStems(f.getResult());});
 }
 void refreshPitch(){pitch.setEnabled(!snap.busy&&snap.duration>0);pitchReset.setEnabled(pitch.isEnabled());if(!pitch.isMouseButtonDown())pitch.setValue(snap.state.globalPitch,dontSendNotification);}
 void updatePadColours(){for(int i=0;i<16;++i){int ix=snap.state.bank*128+page*16+i;bool valid=ix<(int)snap.state.chops.size()&&snap.state.chops[ix].end>snap.state.chops[ix].start;auto& p=*pads[i];p.getProperties().set("palmSelected",ix==selected&&valid);p.getProperties().set("palmPlaying",shownPlayback.active&&shownPlayback.pad==ix);p.setColour(TextButton::buttonColourId,valid?padColour(ix):Colour(0xff101010));p.repaint();}}
 void updatePads(){refreshPitch();repaint(waveRect);bool ok=selected>=0&&selected<(int)snap.state.chops.size()&&snap.state.chops[selected].end>snap.state.chops[selected].start&&!snap.busy;audition.setEnabled(ok);for(int i=0;i<16;++i){int ix=snap.state.bank*128+page*16+i;bool valid=ix<(int)snap.state.chops.size()&&snap.state.chops[ix].end>snap.state.chops[ix].start;pads[i]->setButtonText(String(ix+1).paddedLeft('0',3)+"  |  "+String(page*16+i));pads[i]->setEnabled(valid&&!snap.busy);}updatePadColours();}

 void timerCallback()override{
  if(!isShowing())return;
  if(isShowing()&&!videoOnly){const auto now=std::chrono::steady_clock::now();if(!titleStarted)titleStarted=now;const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(now-*titleStarted).count();const auto nextTitle=ba::ui::terminalTitleFrame(static_cast<std::uint64_t>(elapsed));if(nextTitle.characters!=titleFrame.characters||nextTitle.cursor!=titleFrame.cursor){titleFrame=nextTitle;repaint(area(ba::ui::Title));}}
  syncDetachedButton();
  bool changed=false;
  if(++tick%6==0||lastSnapshotRevision<0){changed=proc.refreshSnapshot(snap,lastSnapshotRevision);if(changed){
   invalidateWave();
   if(snap.identity!=lastFolder||snap.duration!=lastDuration||snap.filename!=lastSource){lastFolder=snap.identity;lastDuration=snap.duration;lastSource=snap.filename;zoom=ba::ui::initialFollowZoom(snap.duration,snap.state.bpm);viewStart=ba::ui::initialFollowStart(snap.duration,viewSpan(),snap.leadIn);cursorTime=-1;shownPlayback={};lastCursorX=-1;dragging=false;navDrag=false;dragPad=-1;selected=0;page=0;pages.setSelectedId(1,dontSendNotification);frame=Image();loader.clear();lastVideoIndex=0;}
if(!bpm.hasKeyboardFocus(false))bpm.setText(String(snap.state.bpm,2),false);bank.setSelectedId(snap.state.bank+1,dontSendNotification);undo.setEnabled(snap.undo&&!snap.busy);redo.setEnabled(snap.redo&&!snap.busy);find.setEnabled(snap.duration>0&&!snap.busy);open.setEnabled(!snap.busy);for(int i=0;i<4;++i){stemButtons[i].setEnabled(snap.hasStems&&!snap.busy);stemFaders[i].setEnabled(snap.hasStems&&!snap.busy);if(!stemFaders[i].isMouseButtonDown(true)&&!stemFaders[i].hasKeyboardFocus(true))stemFaders[i].setValue(snap.stemLevels[i]*100.,dontSendNotification);stemButtons[i].setColour(TextButton::buttonColourId,snap.hasStems&&(snap.mask&(1<<i))?Colour(0xff255b25):Colour(0xff161616));}sync.setButtonText(snap.state.sync?"SYNC ON":"SYNC OFF");playMode.setSelectedId((int)snap.state.playback+1,dontSendNotification);mono.setButtonText(snap.state.mono?"MONO":"POLY");snapButton.setButtonText(snap.state.snap?"SNAP ON":"SNAP OFF");updatePads();gridAuto.setEnabled(snap.duration>0&&!snap.busy);bpmOnline.setEnabled(snap.duration>0&&!snap.busy);videoFull.setEnabled(snap.video||videoOnly);if(!snap.video&&videoOnly)setVideoOnly(false);syncDetachedButton();   repaint();}}
  if(tick%12==0||lastSnapshotRevision<0){if(firstLaunch.isVisible())firstLaunch.refresh();auto msg=proc.engines.message();int percent=proc.engines.running()?proc.engines.percent():-1;if(percent>=0)msg=String(percent)+"% | "+msg;if(msg!=engineMessage||percent!=shownEngineProgress){engineMessage=msg;shownEngineProgress=percent;repaint(area(ba::ui::Status));}bool install=proc.engines.running(),ready=ba_install::aiReady();if(pendingVideo.existsAsFile()&&!install&&!snap.busy){auto f=pendingVideo;pendingVideo=File();if(ba_install::videoTool().existsAsFile()){proc.engines.clear();proc.load(f,{},pendingVideoQuality);}}stemImport.setButtonText(snap.stemBusy?"CANCEL STEMS":install?"CANCEL INSTALL":ready?"AI STEMS":"INSTALL AI");stemImport.setEnabled(snap.stemBusy||install||!ready||(snap.duration>0&&!snap.busy));}
  int videoPercent=proc.videoCacheProgress.load();if(videoPercent!=shownVideoProgress){shownVideoProgress=videoPercent;repaint(videoRect);}
  bool canPreview=ba::sourceControlsReady(snap.duration,snap.busy);sourcePlay.setEnabled(canPreview);sourceRestart.setEnabled(canPreview);String playText=proc.sourcePlaying.load()?"PAUSE":"PLAY SAMPLE";if(sourcePlay.getButtonText()!=playText)sourcePlay.setButtonText(playText);
  double pos=proc.playPos.load();double host=proc.hostBpm.load();PlaybackDisplay trace;if(proc.readPlayback(trace)){if(trace.pad!=shownPlayback.pad||trace.active!=shownPlayback.active||trace.origin!=shownPlayback.origin){shownPlayback=trace;updatePadColours();repaint(waveRect);}else if(trace.position!=shownPlayback.position){auto old=shownPlayback.position;shownPlayback=trace;int x=cursorX(old),z=cursorX(trace.position);if(x>=0&&z>=0){int l=std::min(x,z)-5,r=std::max(x,z)+6;repaint(juce::Rectangle<int>(l,waveRect.getY(),r-l,waveRect.getHeight()).getIntersection(waveRect));}else repaint(waveRect);}}
  cursorTime=pos;
  if(!videoOnly){
   if(snap.state.adaptive&&tick%6==0)repaint(waveLabelText());
   if(followEnabled&&!navDrag&&!dragging&&dragPad<0&&!isMouseButtonDown()){double next=ba::ui::followStart(viewStart,viewSpan(),snap.duration,pos);if(next!=viewStart){viewStart=next;lastCursorX=-1;repaint(waveRect);}}
   int x=cursorX(pos);if(x!=lastCursorX){repaintCursor(lastCursorX);lastCursorX=x;repaintCursor(x);}if(host!=lastHost){lastHost=host;repaint(area(ba::ui::HostLabel));}
  }
  if(snap.video&&!detachedVisible()){auto bounds=videoOnly?getLocalBounds():videoRect;auto target=bounds;int index=ba::ui::videoFrameIndex(pos,lastVideoIndex,previewFps);lastVideoIndex=index;FrameLoader::Request request{snap.folder,index,target.getWidth(),target.getHeight()};loader.request(request);
   if(auto ready=loader.take()){if(ready->image.isValid()&&ready->request.folder==snap.folder&&std::abs(ready->request.index-index)<=3){frame=std::move(ready->image);if(isShowing())repaint(bounds);}}
  }
 }

 std::optional<std::chrono::steady_clock::time_point> titleStarted;ba::ui::TitleFrame titleFrame;
 TerminalLook terminal;Processor& proc;FirstLaunch firstLaunch;OnlinePage onlinePage;Snapshot snap;ba::ui::Layout geometry{};juce::Rectangle<int> videoRect,waveRect;TextButton open,find,undo,redo,half,doubleB,sync,mono,snapButton,zoomOut,zoomIn,audition,stemImport,videoFull,videoDetach,videoQuality,bpmOnline,pitchReset,gridAuto,follow,engineMenu,onlineButton,sourcePlay,sourceRestart;std::array<TextButton,4> stemButtons;std::array<Slider,4> stemFaders;ComboBox mode,count,step,bank,pages,playMode;TextEditor bpm;Slider variation,pitch;std::array<std::unique_ptr<TextButton>,16> pads;std::unique_ptr<FileChooser> chooser;bool rememberSize=false;bool wasDetached=false;int lastVideoIndex=0;int shownVideoProgress=-1,shownEngineProgress=-1;int page=0,selected=0;PlaybackDisplay shownPlayback;double zoom=1,viewStart=0,lastDuration=0,cursorTime=-1,waveCacheLeft=0,waveCacheSpan=0;String lastSource,engineMessage;bool navDrag=false;int navStartX=0;double navStartView=0,navTime=0;double dragAnchor=0;int dragPad=-1;ba::Chop dragChop,dragOriginal;bool dragging=false,videoOnly=false,originalQuality=true,dropHover=false,followEnabled=true;Image frame,waveCache;FrameLoader loader;File lastFolder,pendingVideo;bool pendingVideoQuality=true;int lastSnapshotRevision=-1,lastCursorX=-1;unsigned int tick=0;double lastHost=-1;
};
AudioProcessorEditor* Processor::createEditor(){return new Editor(*this);}
}
AudioProcessor* JUCE_CALLTYPE createPluginFilter(){return new Processor();}
