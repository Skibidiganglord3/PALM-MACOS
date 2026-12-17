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
static bool ffmpegVideoProgress(StringArray args,const File& report,double duration,const std::atomic<bool>& cancel,std::atomic<int>& progress,const std::function<void()>& onProgress){
 StringArray cmd;auto f=toolPath();cmd.add(f.existsAsFile()?f.getFullPathName():"ffmpeg");cmd.add("-progress");cmd.add(report.getFullPathName());cmd.add("-nostats");cmd.addArray(args);
 ChildProcess p;if(cancel.load()||!p.start(cmd,0))return false;
 int elapsed=0;while(!p.waitForProcessToFinish(100)){
  if(cancel.load()||(elapsed+=100)>=480000){p.kill();p.waitForProcessToFinish(2000);return false;}
  onProgress();
  if(elapsed%500==0&&report.existsAsFile())progress.store(videoProgressFromReport(report.loadFileAsString().toStdString(),duration,progress.load()));
 }return !cancel.load()&&p.getExitCode()==0;
}
// Persistent storage selection. Previous roots remain registered so old projects
// and their cached media are never moved or removed by changing the setting.
File defaultMediaStore(){return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("BASample/Media");}
File storageConfig(){return defaultMediaStore().getParentDirectory().getChildFile("storage-roots.txt");}
Array<File> mediaRoots(){Array<File> roots;for(const auto& line:StringArray::fromLines(storageConfig().loadFileAsString())){if(File::isAbsolutePath(line)&&!line.containsChar('\r')&&!line.containsChar('\n')){File f(line);if(!roots.contains(f))roots.add(f);}}if(!roots.contains(defaultMediaStore()))roots.add(defaultMediaStore());return roots;}
File mediaStore(){return mediaRoots().getFirst();}
bool isStoredMedia(const File& f){for(const auto& root:mediaRoots())if(f.isAChildOf(root))return true;return false;}
bool selectMediaStore(const File& root){if(root.createDirectory().failed())return false;auto probe=root.getChildFile("write-test-"+Uuid().toString());if(!probe.replaceWithText("PALM")){probe.deleteFile();return false;}probe.deleteFile();InterProcessLock lock("PALM.Storage.Settings");if(!lock.enter(1000))return false;struct Unlock{InterProcessLock& l;~Unlock(){l.exit();}} unlock{lock};auto roots=mediaRoots();StringArray lines;lines.add(root.getFullPathName());for(const auto& f:roots)if(f!=root)lines.add(f.getFullPathName());auto config=storageConfig();if(config.getParentDirectory().createDirectory().failed())return false;return config.replaceWithText(lines.joinIntoString("\n"));}
File recentDirectory(){return defaultMediaStore().getParentDirectory().getChildFile("RecentSamples");}
void rememberSample(const File& f){if(!f.existsAsFile())return;auto dir=recentDirectory();if(dir.createDirectory().failed())return;dir.getChildFile(String::toHexString(f.getFullPathName().hashCode64())+".txt").replaceWithText(f.getFullPathName());}
struct RecentSample {File file;juce::Time used;};
std::vector<RecentSample> recentSamples(){std::vector<RecentSample> result;auto add=[&](const File& f,juce::Time t){if(!f.hasFileExtension("wav;mp3;flac;aiff;aif;m4a;mp4;mov;mkv;avi;webm;m4v;ogg"))return;for(auto& e:result)if(e.file==f){if(t>e.used)e.used=t;return;}result.push_back({f,t});};for(const auto& entry:recentDirectory().findChildFiles(File::findFiles,false,"*.txt")){auto path=entry.loadFileAsString();if(File::isAbsolutePath(path))add(File(path),entry.getLastModificationTime());} // Backfill media imported with older versions; never scan generated frames.
for(const auto& root:mediaRoots())if(root.isDirectory())for(const auto& folder:root.findChildFiles(File::findDirectories,false,"*"))for(const auto& f:folder.findChildFiles(File::findFiles,false,"*"))add(f,f.getLastModificationTime());std::sort(result.begin(),result.end(),[](const auto& a,const auto& b){return a.used>b.used;});return result;}

File stemNative(){
#if JUCE_MAC
 return ba_install::assets().getChildFile("ai/ba_stems_native");
#else
 return ba_install::nativeDir().getChildFile("ba_stems_native.exe");
#endif
}
// Disk-backed planar float PCM; the OS can reclaim unneeded pages.
struct StemDisk {File file;bool temporary=true;std::unique_ptr<MemoryMappedFile> map;~StemDisk(){map.reset();if(temporary)file.deleteFile();}const float* channel(int c,int n)const{return static_cast<const float*>(map->getData())+(int64)c*n;}};
struct Media {File original,folder,persistent,videoFolder,uncommittedVideoFolder;String bpmQuery;int analysisVersion=7;AudioBuffer<float> audio;std::array<std::unique_ptr<StemDisk>,4> stems;int mask=15;ba::StemLevels stemLevels=ba::defaultStemLevels;bool hasStems=false,stemsCached=false;double rate=44100;std::vector<float> overview;std::vector<std::array<float,3>> bands;bool video=false,originalQuality=false;~Media(){for(auto& stem:stems)stem.reset();if(uncommittedVideoFolder.isDirectory())uncommittedVideoFolder.deleteRecursively();if(folder.isDirectory())folder.deleteRecursively();}};
static void readStems(Media& target,const File& folder,int mask,int length,const File& scratch){
 std::array<std::unique_ptr<StemDisk>,4> tracks;const char* names[]={"vocals.wav","other.wav","bass.wav","drums.wav"};AudioFormatManager fm;fm.registerBasicFormats();
 constexpr int block=16384;std::vector<float> out(block);
 for(int k=0;k<4;++k){std::unique_ptr<AudioFormatReader> rd(fm.createReaderFor(folder.getChildFile(names[k])));if(!rd||rd->sampleRate<1000||rd->sampleRate>192000||rd->lengthInSamples<2)throw std::runtime_error("Missing or invalid stem WAV");double ratio=rd->sampleRate/target.rate;if(std::abs(rd->lengthInSamples/rd->sampleRate-length/target.rate)>.15)throw std::runtime_error("Stem duration differs from sample");
  auto track=std::make_unique<StemDisk>();auto source=folder.getChildFile(names[k]);auto disk=folder.getChildFile("palm-"+String(k)+"-"+String(length)+"-"+String(target.rate,3)+"-"+String(source.getSize())+"-"+String(source.getLastModificationTime().toMilliseconds())+".raw");const auto bytes=(int64)length*2*sizeof(float);
  if(disk.getSize()==bytes){track->file=disk;track->temporary=false;track->map=std::make_unique<MemoryMappedFile>(disk,MemoryMappedFile::readOnly);if(track->map->getData()&&track->map->getSize()==(size_t)bytes){tracks[k]=std::move(track);continue;}track->map.reset();track->temporary=true;}
  track->file=scratch.getChildFile("pcm-"+Uuid().toString()+".raw");
  {FileOutputStream writer(track->file,65536);if(!writer.openedOk())throw std::runtime_error("Cannot create stem PCM cache");AudioBuffer<float> src(2,(int)std::ceil(block*ratio)+4);
   for(int c=0;c<2;++c)for(int j=0;j<length;j+=block){int count=std::min(block,length-j);int64 first=(int64)std::floor(j*ratio),last=(int64)std::floor((j+count-1)*ratio)+1;int n=(int)std::max<int64>(0,std::min<int64>(rd->lengthInSamples-first,last-first+1));src.clear();if(n>0&&!rd->read(&src,0,n,first,true,true))throw std::runtime_error("Stem decode failed");auto* in=src.getReadPointer(rd->numChannels==1?0:c);if(ratio==1.0&&n>=count){for(int i=0;i<count;++i){out[i]=in[i];if(!std::isfinite(out[i]))throw std::runtime_error("Invalid stem sample");}}else for(int i=0;i<count;++i){double pos=(j+i)*ratio-first;int at=(int)pos;out[i]=at>=n?0.f:in[at]+(in[std::min(at+1,n-1)]-in[at])*(float)(pos-at);if(!std::isfinite(out[i]))throw std::runtime_error("Invalid stem sample");}if(!writer.write(out.data(),(size_t)count*sizeof(float)))throw std::runtime_error("Stem PCM write failed");}
   writer.flush();if(writer.getStatus().failed())throw std::runtime_error("Stem PCM flush failed");}
  // New planar PCM is temporary; persistent WAVs remain the project source.
  track->map=std::make_unique<MemoryMappedFile>(track->file,MemoryMappedFile::readOnly);if(!track->map->getData()||track->map->getSize()!=(size_t)length*2*sizeof(float))throw std::runtime_error("Stem PCM mapping failed");tracks[k]=std::move(track);
 }target.stems=std::move(tracks);target.mask=mask&15;target.hasStems=true;
}
static String cleanBpmTitle(const String& value){return String::fromUTF8(ba::bpmTitle(value.toStdString()).c_str());}
static String embeddedBpmTitle(const AudioFormatReader* rd){if(!rd)return {};String title,artist;for(const auto& key:rd->metadataValues.getAllKeys()){auto k=key.toLowerCase();auto v=rd->metadataValues.getValue(key,String());if(k=="title"||k=="inam"||k=="tit2")title=cleanBpmTitle(v);else if(k=="artist"||k=="iart"||k=="tpe1")artist=cleanBpmTitle(v);}return title.isNotEmpty()?(artist.isNotEmpty()?artist+" - "+title:title):String();}
static bool writeFloatWav(const File& path,const AudioBuffer<float>& audio,double rate,const std::function<void()>& check={}){
 if(rate<1000||rate>192000)return false;FileOutputStream stream(path,65536);if(!stream.openedOk())return false;const int length=audio.getNumSamples(),sr=(int)std::round(rate);auto u32=[&](int v){return stream.writeInt(v);};auto u16=[&](short v){return stream.writeShort(v);};if(!stream.write("RIFF",4)||!u32(48+length*8)||!stream.write("WAVEfmt ",8)||!u32(16)||!u16(3)||!u16(2)||!u32(sr)||!u32(sr*8)||!u16(8)||!u16(32)||!stream.write("fact",4)||!u32(4)||!u32(length)||!stream.write("data",4)||!u32(length*8))return false;std::vector<float> interleaved(32768);auto* l=audio.getReadPointer(0);auto* r=audio.getReadPointer(1);for(int j=0;j<length;j+=16384){if(check)check();int n=std::min(16384,length-j);for(int i=0;i<n;++i){interleaved[2*i]=l[j+i];interleaved[2*i+1]=r[j+i];}if(!stream.write(interleaved.data(),n*8))return false;}stream.flush();return stream.getStatus().wasOk();}
static bool smartRoundingEnabled(){return !ba_install::root().getChildFile("DISABLE_BPM_ROUNDING.txt").existsAsFile();}
static ba::Analysis analyseAudio(const AudioBuffer<float>& audio,double rate,int version){bool modern=version>=2;int length=audio.getNumSamples(),stride=std::max(1,(int)(rate/12000));std::vector<float> mono;mono.reserve((length+stride-1)/stride);auto* l=audio.getReadPointer(0);auto* r=audio.getReadPointer(1);bool single=false;if(modern){double mid=0,side=0;for(int i=0;i<length;i+=16){double x=l[i]+r[i],y=l[i]-r[i];mid+=x*x;side+=y*y;}single=side>8*std::max(1e-12,mid);}for(int i=0;i<length;i+=stride){float sum=0;int end=std::min(length,i+stride);for(int j=i;j<end;++j)sum+=single?l[j]:(l[j]+r[j])*.5f;mono.push_back(sum/(end-i));}auto a=ba::analyse(mono,rate/stride,modern,version>=3,version>=4,version>=5,version>=6,version>=7);a.duration=length/rate;return a;}
static File cacheFor(const Media& m,bool modern){if(!m.persistent.existsAsFile())return {};return m.persistent.getSiblingFile("PalmCache-026-"+String(m.persistent.getSize())+"-"+String(m.persistent.getLastModificationTime().toMilliseconds())+(modern?"-new":"-legacy"));}
static bool readAnalysis(const File& file,Media& m,ba::Analysis& a,double duration){
 if(!file.existsAsFile()||file.getSize()>8*1024*1024)return false;auto x=XmlDocument::parse(file);if(!x||!x->hasTagName("PalmAnalysis026")||std::abs(x->getDoubleAttribute("duration")-duration)>.00001||x->getDoubleAttribute("rate")!=m.rate)return false;
 ba::Analysis next;next.duration=duration;next.bpm=x->getDoubleAttribute("bpm");next.phase=x->getDoubleAttribute("phase");next.confidence=x->getDoubleAttribute("confidence");next.leadIn=x->getDoubleAttribute("lead");next.attackAligned=x->getBoolAttribute("attackAligned",false);for(int i=0;i<4;++i){double b=x->getDoubleAttribute("tempoCandidate"+String(i),0);if(std::isfinite(b)&&b>=20&&b<=400)next.tempoAlternatives.push_back(b);}if(!std::isfinite(next.bpm)||next.bpm<20||next.bpm>400||!std::isfinite(next.phase)||!std::isfinite(next.confidence)||!std::isfinite(next.leadIn))return false;
 std::vector<float> overview;std::vector<std::array<float,3>> bands;for(auto* e:x->getChildIterator()){if(e->hasTagName("p")){ba::Peak p{e->getDoubleAttribute("t"),e->getDoubleAttribute("s"),e->getDoubleAttribute("l"),e->getDoubleAttribute("m"),e->getDoubleAttribute("h")};if(!std::isfinite(p.time)||!std::isfinite(p.strength)||!std::isfinite(p.low)||!std::isfinite(p.mid)||!std::isfinite(p.high)||p.time<0||p.time>duration+.1||(!next.peaks.empty()&&p.time<next.peaks.back().time))return false;next.peaks.push_back(p);}else if(e->hasTagName("b")){double t=e->getDoubleAttribute("t");if(!std::isfinite(t)||(!next.beats.empty()&&t<=next.beats.back()))return false;next.beats.push_back(t);}else if(e->hasTagName("w")){float v=(float)e->getDoubleAttribute("p");std::array<float,3> b{{(float)e->getDoubleAttribute("l"),(float)e->getDoubleAttribute("m"),(float)e->getDoubleAttribute("h")}};if(!std::isfinite(v)||!std::isfinite(b[0])||!std::isfinite(b[1])||!std::isfinite(b[2]))return false;overview.push_back(v);bands.push_back(b);}}
 if(overview.size()!=1200||next.peaks.size()>15000||next.beats.size()>3000)return false;m.overview=std::move(overview);m.bands=std::move(bands);a=std::move(next);return true;
}
static void writeAnalysis(const File& file,const Media& m,const ba::Analysis& a){XmlElement x("PalmAnalysis026");x.setAttribute("duration",a.duration);x.setAttribute("rate",m.rate);x.setAttribute("bpm",a.bpm);x.setAttribute("phase",a.phase);x.setAttribute("confidence",a.confidence);x.setAttribute("lead",a.leadIn);x.setAttribute("attackAligned",a.attackAligned);for(size_t i=0;i<a.tempoAlternatives.size()&&i<4;++i)x.setAttribute("tempoCandidate"+String((int)i),a.tempoAlternatives[i]);for(auto p:a.peaks){auto* e=x.createNewChildElement("p");e->setAttribute("t",p.time);e->setAttribute("s",p.strength);e->setAttribute("l",p.low);e->setAttribute("m",p.mid);e->setAttribute("h",p.high);}for(auto t:a.beats)x.createNewChildElement("b")->setAttribute("t",t);for(size_t i=0;i<m.overview.size();++i){auto* e=x.createNewChildElement("w");e->setAttribute("p",(double)m.overview[i]);e->setAttribute("l",(double)m.bands[i][0]);e->setAttribute("m",(double)m.bands[i][1]);e->setAttribute("h",(double)m.bands[i][2]);}auto tmp=file.getSiblingFile("analysis-"+Uuid().toString()+".tmp");if(x.writeTo(tmp))tmp.moveFileTo(file);tmp.deleteFile();}
static bool stemFiles(const File& dir){for(auto name:{"vocals.wav","other.wav","bass.wav","drums.wav"})if(!dir.getChildFile(name).existsAsFile())return false;return true;}
struct Snapshot {std::shared_ptr<const Media> waveMedia;ba::State state;std::vector<double> beats,tempoAlternatives;double leadIn=0;std::vector<float> overview;std::vector<std::array<float,3>> bands;String filename,status,bpmQuery;double duration=0,confidence=0;File folder,identity;bool video=false,originalQuality=false,undo=false,redo=false,busy=false,bpmProcessing=false,stemBusy=false,hasStems=false;int mask=15;ba::StemLevels stemLevels=ba::defaultStemLevels;};
/*PIANOROLL-BEGIN*/
// PALM standalone piano roll: draw / move / resize / delete notes, snap, zoom, velocity lane,
// loop and playback that triggers pads through a MIDI sink supplied by the processor.

namespace ba_roll {
using namespace juce;

struct Note { double start=0, len=1; int pitch=60, vel=100; bool sel=false; };

class Roll final : public Component {
public:
 std::function<void(const MidiMessage&)> sink;
 std::function<int()> padBase;
 std::function<void()> changed;
 std::function<void()> togglePlay;
 std::vector<Note> notes;
 int bars=1;
 std::function<void()> onBars;
 double snapBeats=0.25;
 double playheadBeat=-1;

 Roll(){setWantsKeyboardFocus(true);scrollY=(double)(127-72)*rowH;}
 ~Roll() override {stopAudition();}

 double totalBeats()const{return (bars+1)*4.0;}
 double loopBeats()const{return bars*4.0;}
 void fitBars(){double e=0;for(auto& n:notes)e=std::max(e,n.start+n.len);const int b=jlimit(1,63,(int)std::ceil(e/4.0-1e-9));if(b!=bars){bars=b;clampScroll();repaint();if(onBars)onBars();}}
 void setSnap(double s){snapBeats=s;}
 void zoomBy(double f){pxPerBeat=jlimit(8.0,400.0,pxPerBeat*f);clampScroll();repaint();}
 void clearAll(){notes.clear();anchor=-1;fitBars();repaint();if(changed)changed();}

 String toText()const{String t;t<<"bars "<<bars<<"\n";for(auto& n:notes)t<<String(n.start,5)<<" "<<String(n.len,5)<<" "<<n.pitch<<" "<<n.vel<<"\n";return t;}
 void fromText(const String& text){
  notes.clear();
  for(auto& line:StringArray::fromLines(text)){
   auto tok=StringArray::fromTokens(line.trim()," ",""); 
   if(tok.size()==2&&tok[0]=="bars"){bars=jlimit(1,32,tok[1].getIntValue());continue;}
   if(tok.size()==4){Note n;n.start=tok[0].getDoubleValue();n.len=tok[1].getDoubleValue();n.pitch=jlimit(0,127,tok[2].getIntValue());n.vel=jlimit(1,127,tok[3].getIntValue());if(n.len>0&&n.start>=0)notes.push_back(n);}
  }
  anchor=-1;fitBars();repaint();
 }

 void paint(Graphics& g) override {
  g.fillAll(Colour(0xff090909));
  const auto grid=gridRect();
  // rows
  g.saveState();g.reduceClipRegion(grid);
  const int lo=jlimit(0,127,(int)std::floor(127-(scrollY+grid.getHeight())/rowH)),hi=jlimit(0,127,(int)std::ceil(127-scrollY/rowH));
  const int base=padBase?padBase():60;
  for(int p=lo;p<=hi;++p){
   const int y=rowY(p);
   const bool black=isBlack(p),pad=(p>=base&&p<base+16);
   g.setColour(Colour(black?0xff0d0d0d:0xff141414));
   if(pad)g.setColour(Colour(black?0xff12200f:0xff17290f).withAlpha(1.0f));
   g.fillRect(grid.getX(),y,grid.getWidth(),(int)rowH);
   g.setColour(Colour(0xff1f1f1f));g.drawHorizontalLine(y+(int)rowH-1,(float)grid.getX(),(float)grid.getRight());
   if(p%12==0){g.setColour(Colour(0xff2c2c2c));g.drawHorizontalLine(y+(int)rowH-1,(float)grid.getX(),(float)grid.getRight());}
  }
  // vertical lines
  const double step=gridStep();
  for(double b=0;b<=totalBeats()+1e-9;b+=step){
   const int x=beatX(b);if(x<grid.getX()||x>grid.getRight())continue;
   const bool bar=std::fmod(b,4.0)<1e-9,beat=std::fmod(b,1.0)<1e-9;
   g.setColour(Colour(bar?0xff4a4a4a:beat?0xff303030:0xff1d1d1d));
   g.drawVerticalLine(x,(float)grid.getY(),(float)grid.getBottom());
  }
  // end of clip
  g.setColour(Colour(0x30000000));
  {const int x=beatX(totalBeats());if(x<grid.getRight())g.fillRect(x,grid.getY(),grid.getRight()-x,grid.getHeight());}
  {const int x=beatX(loopBeats()),x2=std::min(beatX(totalBeats()),grid.getRight());if(x<x2){g.setColour(Colour(0x30000000));g.fillRect(x,grid.getY(),x2-x,grid.getHeight());}}
  // notes
  for(int i=0;i<(int)notes.size();++i){
   auto r=noteRect(notes[(size_t)i]);if(!r.intersects(grid))continue;
   const float v=notes[(size_t)i].vel/127.0f;
   g.setColour(Colour(0xff55ed48).withMultipliedBrightness(0.45f+0.55f*v));
   g.fillRect(r.reduced(0,1));
   g.setColour(notes[(size_t)i].sel?Colours::white:Colour(0xff0b2a08));g.drawRect(r.reduced(0,1),1);
  }
  if(dragMode==Drag::lasso){g.setColour(Colour(0x2255ed48));g.fillRect(lasso);g.setColour(Colour(0xff55ed48));g.drawRect(lasso,1);}
  // playhead
  if(playheadBeat>=0){const int x=beatX(playheadBeat);g.setColour(Colour(0xffeac16c));g.drawVerticalLine(x,(float)rulerH,(float)(getHeight()));}
  g.restoreState();
  // keys
  g.saveState();g.reduceClipRegion(keysRect());
  for(int p=lo;p<=hi;++p){
   const int y=rowY(p);const bool black=isBlack(p);
   const bool pad=(p>=base&&p<base+16);
   g.setColour(black?Colour(0xff1a1a1a):Colour(pad?0xffcfe8c9:0xffd8d8d8));
   g.fillRect(0,y,keysW-1,(int)rowH-1);
   if(p==auditioned){g.setColour(Colour(0xff55ed48));g.fillRect(0,y,keysW-1,(int)rowH-1);}
   if(p%12==0){g.setColour(Colours::black);g.setFont(Font(FontOptions(Font::getDefaultMonospacedFontName(),10.f,Font::plain)));g.drawText("C"+String(p/12-1),2,y,keysW-6,(int)rowH,Justification::centredRight);}
  }
  g.restoreState();
  // ruler
  g.setColour(Colour(0xff111111));g.fillRect(0,0,getWidth(),rulerH);
  g.setFont(Font(FontOptions(Font::getDefaultMonospacedFontName(),11.f,Font::plain)));
  g.saveState();g.reduceClipRegion(juce::Rectangle<int>(keysW,0,getWidth()-keysW,rulerH));
  for(int bar=0;bar<bars+1;++bar){const int x=beatX(bar*4.0);g.setColour(Colour(0xffc4c4c4));g.drawText(String(bar+1),x+3,0,40,rulerH,Justification::centredLeft);g.setColour(Colour(0xff4a4a4a));g.drawVerticalLine(x,0.f,(float)rulerH);}
  g.restoreState();
  g.setColour(Colour(0xff4a4a4a));g.drawHorizontalLine(rulerH-1,0.f,(float)getWidth());
  // velocity lane
  const auto vr=velRect();
  g.setColour(Colour(0xff0d0d0d));g.fillRect(vr);g.setColour(Colour(0xff4a4a4a));g.drawHorizontalLine(vr.getY(),0.f,(float)getWidth());
  g.setColour(Colour(0xff777777));g.setFont(Font(FontOptions(Font::getDefaultMonospacedFontName(),10.f,Font::plain)));g.drawText("VELOCITY",2,vr.getY(),keysW-4,vr.getHeight(),Justification::centred);
  g.saveState();g.reduceClipRegion(juce::Rectangle<int>(keysW,vr.getY(),getWidth()-keysW,vr.getHeight()));
  for(int i=0;i<(int)notes.size();++i){
   const int x=beatX(notes[(size_t)i].start);if(x<keysW-6||x>getWidth())continue;
   const int h=(int)((vr.getHeight()-6)*notes[(size_t)i].vel/127.0);
   g.setColour(notes[(size_t)i].sel?Colours::white:Colour(0xff55ed48));
   g.fillRect(x,vr.getBottom()-3-h,5,h);
  }
  g.restoreState();
 }

 void resized() override {clampScroll();}

 void mouseDown(const MouseEvent& e) override {
  grabKeyboardFocus();dragMode=Drag::none;creating=false;lastDp=0;
  const auto p=e.getPosition();
  const bool ctrl=e.mods.isCtrlDown()||e.mods.isCommandDown();
  if(keysRect().contains(p)){auditionStart(pitchAt(p.y),lastVel);dragMode=Drag::keys;return;}
  if(velRect().contains(p)){
   const int i=noteAtVelX(p.x);
   if(i>=0){if(!notes[(size_t)i].sel){if(!ctrl)selectNone();notes[(size_t)i].sel=true;}anchor=i;dragMode=Drag::velocity;setVelFromY(i,p.y);}
   repaint();return;
  }
  if(p.y<rulerH||!gridRect().contains(p))return;
  const int hit=noteAt(p);
  if(e.mods.isRightButtonDown()||e.mods.isPopupMenu()){if(hit>=0){notes.erase(notes.begin()+hit);anchor=-1;fitBars();repaint();if(changed)changed();}return;}
  if(hit>=0){
   auto& n=notes[(size_t)hit];
   if(ctrl){n.sel=!n.sel;repaint();return;}
   if(!n.sel){selectNone();n.sel=true;}
   anchor=hit;orig=notes;grabBeat=xToBeat(p.x)-n.start;
   const auto r=noteRect(n);
   dragMode=(p.x>=r.getRight()-6&&r.getWidth()>10)?Drag::resize:Drag::move;
   repaint();return;
  }
  if(e.mods.isShiftDown()){
   baseSel.assign(notes.size(),0);for(size_t i=0;i<notes.size();++i)baseSel[i]=notes[i].sel?1:0;
   lassoStart=p;lasso=juce::Rectangle<int>(p.x,p.y,0,0);dragMode=Drag::lasso;return;
  }
  selectNone();
  Note n;n.pitch=pitchAt(p.y);n.start=jlimit(0.0,totalBeats()-0.0625,snap(xToBeat(p.x),true));n.len=std::min(lastLen,totalBeats()-n.start);n.vel=lastVel;n.sel=true;
  if(n.len<=0)return;
  notes.push_back(n);anchor=(int)notes.size()-1;orig=notes;creating=true;dragMode=Drag::resize;
  auditionStart(n.pitch,n.vel);repaint();
 }

 void mouseDrag(const MouseEvent& e) override {
  const auto p=e.getPosition();
  if(dragMode==Drag::keys){const int pit=pitchAt(p.y);if(pit!=auditioned)auditionStart(pit,lastVel);return;}
  if(dragMode==Drag::lasso){
   const auto g=gridRect();
   lasso=juce::Rectangle<int>::leftTopRightBottom(std::min(lassoStart.x,p.x),std::min(lassoStart.y,p.y),std::max(lassoStart.x,p.x),std::max(lassoStart.y,p.y)).getIntersection(g);
   for(size_t i=0;i<notes.size()&&i<baseSel.size();++i)notes[i].sel=baseSel[i]!=0||noteRect(notes[i]).intersects(lasso);
   repaint();return;
  }
  if(anchor<0||anchor>=(int)notes.size()||orig.size()!=notes.size())return;
  const size_t a=(size_t)anchor;
  if(dragMode==Drag::velocity){setVelFromY(anchor,p.y);repaint();return;}
  if(dragMode==Drag::move){
   double minS=1e9,maxE=-1e9;int minP=127,maxP=0;
   for(auto& o:orig)if(o.sel){minS=std::min(minS,o.start);maxE=std::max(maxE,o.start+o.len);minP=std::min(minP,o.pitch);maxP=std::max(maxP,o.pitch);}
   double d=snap(xToBeat(p.x)-grabBeat,false)-orig[a].start;
   const double lo=-minS,hi=std::max(lo,totalBeats()-maxE);d=jlimit(lo,hi,d);
   const int dp=jlimit(-minP,127-maxP,pitchAt(p.y)-orig[a].pitch);
   for(size_t i=0;i<notes.size();++i)if(orig[i].sel){notes[i].start=orig[i].start+d;notes[i].pitch=orig[i].pitch+dp;}
   if(dp!=lastDp){lastDp=dp;auditionStart(notes[a].pitch,notes[a].vel);}
   repaint();
  } else if(dragMode==Drag::resize){
   const double minLen=snapBeats>0?snapBeats:0.0625;
   const double end=snap(xToBeat(p.x),true);
   if(creating){auto& n=notes[a];n.len=jlimit(minLen,std::max(minLen,totalBeats()-n.start),end-n.start);}
   else{
    const double delta=end-(orig[a].start+orig[a].len);
    for(size_t i=0;i<notes.size();++i)if(orig[i].sel)notes[i].len=jlimit(minLen,std::max(minLen,totalBeats()-orig[i].start),orig[i].len+delta);
   }
   fitBars();repaint();
  }
 }

 void mouseUp(const MouseEvent&) override {
  stopAudition();fitBars();
  const bool edited=dragMode==Drag::move||dragMode==Drag::resize||dragMode==Drag::velocity;
  if(anchor>=0&&anchor<(int)notes.size()){
   if(dragMode==Drag::move||dragMode==Drag::resize)lastLen=notes[(size_t)anchor].len;
   if(dragMode==Drag::velocity)lastVel=notes[(size_t)anchor].vel;
  }
  if(dragMode==Drag::lasso){lasso=juce::Rectangle<int>();repaint();}
  if(edited&&changed)changed();
  dragMode=Drag::none;creating=false;
 }

 void mouseWheelMove(const MouseEvent& e,const MouseWheelDetails& w) override {
  if(e.mods.isCtrlDown()||e.mods.isCommandDown()){zoomBy(w.deltaY>0?1.15:1.0/1.15);return;}
  if(e.mods.isShiftDown()){scrollX-=w.deltaY*300.0;clampScroll();repaint();return;}
  scrollY-=w.deltaY*rowH*6;clampScroll();repaint();
 }

 bool keyPressed(const KeyPress& k) override {
  if(k==KeyPress::deleteKey||k==KeyPress::backspaceKey){if(selectedCount()>0)deleteSelected();return true;}
  if(k==KeyPress('a',ModifierKeys::commandModifier,0)){for(auto& n:notes)n.sel=true;repaint();return true;}
  if(k==KeyPress::escapeKey){selectNone();repaint();return true;}
  if(k==KeyPress::spaceKey){if(togglePlay)togglePlay();return true;}
  return false;
 }

 void setPlaying(bool p){playingState=p;}

private:
 enum class Drag{none,move,resize,velocity,keys,lasso};
 static constexpr int keysW=58,rulerH=20,velH=64;
 double rowH=16,pxPerBeat=64,scrollX=0,scrollY=0,grabBeat=0,lastLen=0.25;
 int anchor=-1,lastVel=100,auditioned=-1,lastDp=0;bool creating=false;std::vector<Note> orig;std::vector<char> baseSel;juce::Rectangle<int> lasso;Point<int> lassoStart;
 bool playingState=false;
 Drag dragMode=Drag::none;

 static bool isBlack(int p){const int m=p%12;return m==1||m==3||m==6||m==8||m==10;}
 juce::Rectangle<int> gridRect()const{return juce::Rectangle<int>(keysW,rulerH,std::max(0,getWidth()-keysW),std::max(0,getHeight()-rulerH-velH));}
 juce::Rectangle<int> keysRect()const{return juce::Rectangle<int>(0,rulerH,keysW,std::max(0,getHeight()-rulerH-velH));}
 juce::Rectangle<int> velRect()const{return juce::Rectangle<int>(0,std::max(rulerH,getHeight()-velH),getWidth(),velH);}
 int rowY(int p)const{return rulerH+(int)((127-p)*rowH-scrollY);}
 int pitchAt(int y)const{return jlimit(0,127,127-(int)std::floor((y-rulerH+scrollY)/rowH));}
 int beatX(double b)const{return keysW+(int)std::lround(b*pxPerBeat-scrollX);}
 double xToBeat(int x)const{return (x-keysW+scrollX)/pxPerBeat;}
 double gridStep()const{double s=snapBeats>0?snapBeats:0.25;while(s*pxPerBeat<8.0)s*=2;return s;}
 double snap(double b,bool)const{if(snapBeats<=0)return std::max(0.0,b);return std::max(0.0,std::floor(b/snapBeats+0.5)*snapBeats);}
 juce::Rectangle<int> noteRect(const Note& n)const{return juce::Rectangle<int>(beatX(n.start),rowY(n.pitch),std::max(3,(int)std::lround(n.len*pxPerBeat)),(int)rowH);}
 int noteAt(Point<int> p)const{for(int i=(int)notes.size()-1;i>=0;--i)if(noteRect(notes[(size_t)i]).contains(p))return i;return -1;}
 int noteAtVelX(int x)const{int best=-1;for(int i=(int)notes.size()-1;i>=0;--i){const int nx=beatX(notes[(size_t)i].start);if(x>=nx-2&&x<=nx+7){best=i;break;}}return best;}
 void setVelFromY(int i,int y){const auto vr=velRect();const double f=1.0-(double)(y-vr.getY()-3)/std::max(1,vr.getHeight()-6);const int v=jlimit(1,127,(int)std::lround(f*127.0));if(notes[(size_t)i].sel){for(auto& n:notes)if(n.sel)n.vel=v;}else notes[(size_t)i].vel=v;}
 void selectNone(){for(auto& n:notes)n.sel=false;}
 int selectedCount()const{int c=0;for(auto& n:notes)if(n.sel)++c;return c;}
 void deleteSelected(){notes.erase(std::remove_if(notes.begin(),notes.end(),[](const Note& n){return n.sel;}),notes.end());anchor=-1;fitBars();repaint();if(changed)changed();}
 void clampScroll(){
  const double maxX=std::max(0.0,totalBeats()*pxPerBeat-(getWidth()-keysW)+40);scrollX=jlimit(0.0,maxX,scrollX);
  const double maxY=std::max(0.0,128*rowH-(getHeight()-rulerH-velH));scrollY=jlimit(0.0,maxY,scrollY);
 }
 void auditionStart(int pit,int vel){
  stopAudition();auditioned=pit;
  if(sink){auto m=MidiMessage::noteOn(1,pit,(uint8)jlimit(1,127,vel));m.setTimeStamp(Time::getMillisecondCounterHiRes()*0.001);sink(m);}
  repaint();
 }
 void stopAudition(){
  if(auditioned<0)return;
  if(sink){auto m=MidiMessage::noteOff(1,auditioned);m.setTimeStamp(Time::getMillisecondCounterHiRes()*0.001);sink(m);}
  auditioned=-1;repaint();
 }
 JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Roll)
};

// Sequencer + toolbar + window.
class RollWindow final : public DocumentWindow, private Timer {
public:
 RollWindow(File storeFile,std::function<void(const MidiMessage&)> midiSink,std::function<double()> bpmGetter,std::function<int()> padBaseGetter)
  : DocumentWindow("PALM - PIANO ROLL",Colour(0xff090909),DocumentWindow::allButtons), store(std::move(storeFile)), sink(std::move(midiSink)), getBpm(std::move(bpmGetter))
 {
  content=new Content(*this);
  content->roll.sink=sink;content->roll.padBase=std::move(padBaseGetter);
  content->roll.changed=[this]{save();};
  content->roll.togglePlay=[this]{togglePlay();};
  if(store.existsAsFile())content->roll.fromText(store.loadFileAsString());
  content->syncControls();
  setUsingNativeTitleBar(true);setResizable(true,true);setResizeLimits(520,300,3000,2000);
  content->setSize(960,500);setContentOwned(content,true);centreWithSize(getWidth(),getHeight());setVisible(true);content->grabKeyboardFocus();
 }
 ~RollWindow() override {stopPlayback();stopTimer();}
 void closeButtonPressed() override {save();setVisible(false);}
 void showAgain(){setVisible(true);toFront(true);if(content)content->grabKeyboardFocus();}

 std::function<void(int,std::vector<Note>,int)> onExport;
 void requestExport(int fmt){stopPlayback();if(onExport)onExport(fmt,content->roll.notes,content->roll.bars);}
 std::vector<Note> notesCopy()const{return content->roll.notes;}
 int barsCount()const{return content->roll.bars;}
 bool isPlaying()const{return playing;}
 void togglePlay(){if(playing)stopPlayback();else startPlayback();}
 void save(){if(store==File())return;store.getParentDirectory().createDirectory();store.replaceWithText(content->roll.toText());}

private:
 class Content final : public Component {
 public:
  explicit Content(RollWindow& w):owner(w){
   setWantsKeyboardFocus(true);
   for(auto* b:{&play,&loop,&clear,&zoomIn,&zoomOut,&exportBtn}){b->setWantsKeyboardFocus(false);b->setColour(TextButton::buttonColourId,Colour(0xff161616));b->setColour(TextButton::textColourOffId,Colours::white);b->setColour(TextButton::textColourOnId,Colour(0xff55ed48));addAndMakeVisible(*b);}
   play.setButtonText("PLAY");loop.setButtonText("LOOP");loop.setClickingTogglesState(true);loop.setToggleState(true,dontSendNotification);
   exportBtn.setButtonText("EXPORT");exportBtn.onClick=[this]{PopupMenu m;m.addItem(1,"Export loop as WAV");m.addItem(2,"Export loop as MP3");m.addItem(3,"Export loop as WAV + MP3");m.showMenuAsync(PopupMenu::Options().withTargetComponent(&exportBtn),[this](int id){if(id>0)owner.requestExport(id);});};
   clear.setButtonText("CLEAR");zoomIn.setButtonText("+");zoomOut.setButtonText("-");
   play.onClick=[this]{owner.togglePlay();};
   clear.onClick=[this]{roll.clearAll();};
   zoomIn.onClick=[this]{roll.zoomBy(1.25);};zoomOut.onClick=[this]{roll.zoomBy(0.8);};
   snapBox.addItemList({"1/4","1/8","1/16","1/32","OFF"},1);snapBox.setSelectedId(3,dontSendNotification);
   snapBox.onChange=[this]{static const double v[]={1.0,0.5,0.25,0.125,0.0};roll.setSnap(v[jlimit(0,4,snapBox.getSelectedId()-1)]);};
   barsLabel.setJustificationType(Justification::centred);barsLabel.setColour(Label::textColourId,Colour(0xffc4c4c4));roll.onBars=[this]{updateBarsLabel();owner.save();};updateBarsLabel();
   snapBox.setWantsKeyboardFocus(false);addAndMakeVisible(snapBox);addAndMakeVisible(barsLabel);addAndMakeVisible(roll);addAndMakeVisible(info);
   info.setColour(Label::textColourId,Colour(0xff777777));info.setText("Click: draw  |  drag: move / right edge: resize  |  Shift+drag: select box  |  Ctrl+click / Ctrl+A: select  |  right-click: delete  |  Space: play",dontSendNotification);
   info.setFont(Font(FontOptions(Font::getDefaultMonospacedFontName(),11.f,Font::plain)));
  }
  void updateBarsLabel(){barsLabel.setText("LOOP: "+String(roll.bars)+(roll.bars==1?" BAR":" BARS"),dontSendNotification);}
  void syncControls(){
   updateBarsLabel();
   snapBox.setSelectedId(3,dontSendNotification);
  }
  void paint(Graphics& g) override {g.fillAll(Colour(0xff090909));}
  bool keyPressed(const KeyPress& k) override {if(k==KeyPress::spaceKey){owner.togglePlay();return true;}return false;}
  void mouseDown(const MouseEvent&) override {grabKeyboardFocus();}
  void resized() override {
   auto r=getLocalBounds();auto bar=r.removeFromTop(30).reduced(4,3);
   play.setBounds(bar.removeFromLeft(70));bar.removeFromLeft(4);loop.setBounds(bar.removeFromLeft(60));bar.removeFromLeft(10);
   snapBox.setBounds(bar.removeFromLeft(70));bar.removeFromLeft(4);barsLabel.setBounds(bar.removeFromLeft(110));bar.removeFromLeft(10);
   zoomOut.setBounds(bar.removeFromLeft(30));bar.removeFromLeft(2);zoomIn.setBounds(bar.removeFromLeft(30));bar.removeFromLeft(10);
   clear.setBounds(bar.removeFromLeft(70));bar.removeFromLeft(10);exportBtn.setBounds(bar.removeFromLeft(80));
   info.setBounds(r.removeFromBottom(18));roll.setBounds(r);
  }
  RollWindow& owner;Roll roll;TextButton play,loop,clear,zoomIn,zoomOut,exportBtn;ComboBox snapBox;Label barsLabel,info;
 };

 File store;std::function<void(const MidiMessage&)> sink;std::function<double()> getBpm;Content* content=nullptr;
 bool playing=false;double t0=0,startLin=0,scheduledLin=0,bpmAtStart=120;
 std::vector<int> pendingOffs;

 static double nowSec(){return Time::getMillisecondCounterHiRes()*0.001;}
 void startPlayback(){
  bpmAtStart=std::clamp(getBpm?getBpm():120.0,20.0,300.0);
  t0=nowSec()+0.03;startLin=0;scheduledLin=0;playing=true;content->roll.setPlaying(true);content->play.setButtonText("STOP");
  startTimer(8);timerCallback();
 }
 void stopPlayback(){
  if(!playing){return;}
  playing=false;stopTimer();content->roll.setPlaying(false);content->roll.playheadBeat=-1;content->play.setButtonText("PLAY");
  if(sink){const double t=nowSec();for(int p=0;p<128;++p){auto m=MidiMessage::noteOff(1,p);m.setTimeStamp(t);sink(m);}auto a=MidiMessage::allNotesOff(1);a.setTimeStamp(t);sink(a);}
  content->roll.repaint();
 }
 void timerCallback() override {
  if(!playing)return;
  const double now=nowSec(),beatsPerSec=bpmAtStart/60.0;
  const double nowLin=startLin+(now-t0)*beatsPerSec;
  const double horizon=nowLin+0.05*beatsPerSec;
  const double len=content->roll.loopBeats();const bool loop=content->loop.getToggleState();
  double a=scheduledLin;
  while(a<horizon-1e-9){
   const double cycleStart=std::floor(a/len)*len;
   double b=std::min(horizon,cycleStart+len);
   if(!loop&&cycleStart>=len-1e-9){stopPlayback();return;}
   const double la=a-cycleStart,lb=b-cycleStart;
   for(auto& n:content->roll.notes){
    if(n.start>=la-1e-9&&n.start<lb-1e-9){
     const double tOn=t0+((cycleStart+n.start)-startLin)/beatsPerSec,tOff=tOn+n.len/beatsPerSec*0.98;
     auto on=MidiMessage::noteOn(1,n.pitch,(uint8)n.vel);on.setTimeStamp(tOn);sink(on);
     auto off=MidiMessage::noteOff(1,n.pitch);off.setTimeStamp(tOff);sink(off);
    }
   }
   a=b;
  }
  scheduledLin=std::max(scheduledLin,horizon);
  double posLin=nowLin;if(posLin<0)posLin=0;
  if(!loop&&posLin>=len){stopPlayback();return;}
  content->roll.playheadBeat=loop?std::fmod(posLin,len):posLin;
  content->roll.repaint();
 }
 JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(RollWindow)
};
}

/*PIANOROLL-END*/
/*EXPORT-BEGIN*/
static void exportChopsAsync(AudioBuffer<float> audio,double rate,std::vector<ba::Chop> chops,File dir,String name,bool wav,bool mp3){
 std::thread([audio=std::move(audio),rate,chops=std::move(chops),dir,name,wav,mp3]{
  const String safeName=File::createLegalFileName(name.isEmpty()?String("PALM"):name);
  auto out=dir.getChildFile(safeName+" chops");out.createDirectory();
  int done=0,mp3Failed=0;const int total=audio.getNumSamples();
  for(size_t i=0;i<chops.size();++i){
   const auto& c=chops[i];const int s=jlimit(0,total,(int)std::floor(c.start*rate)),e=jlimit(0,total,(int)std::ceil(c.end*rate));
   if(e-s<32||audio.getNumChannels()<1)continue;
   AudioBuffer<float> b(2,e-s);
   for(int ch=0;ch<2;++ch)b.copyFrom(ch,0,audio,std::min(ch,audio.getNumChannels()-1),s,e-s);
   if(c.reverse)b.reverse(0,b.getNumSamples());
   if(c.gain>0.f&&c.gain!=1.f)b.applyGain(c.gain);
   const int fade=std::min(b.getNumSamples()/2,(int)(rate*0.004));
   if(fade>0){b.applyGainRamp(0,fade,0.f,1.f);b.applyGainRamp(b.getNumSamples()-fade,fade,1.f,0.f);}
   const String stem=safeName+"_chop_"+String((int)i+1).paddedLeft('0',3);
   const File wavFile=out.getChildFile(stem+".wav");
   const File tmpFile=out.getChildFile(stem+".tmp.wav");
   const File src=wav?wavFile:tmpFile;
   if(!writeFloatWav(src,b,rate))continue;
   if(mp3){StringArray args;args.add("-y");args.add("-i");args.add(src.getFullPathName());args.add("-codec:a");args.add("libmp3lame");args.add("-b:a");args.add("320k");args.add(out.getChildFile(stem+".mp3").getFullPathName());if(!ffmpeg(args,120000))++mp3Failed;}
   if(!wav)tmpFile.deleteFile();
   ++done;
  }
  MessageManager::callAsync([out,done,mp3Failed]{
   String msg=String(done)+" chops exported to:\n"+out.getFullPathName();
   if(mp3Failed>0)msg<<"\n\n"<<String(mp3Failed)<<" MP3 files failed: the MP3 encoder (ffmpeg) is unavailable. Install the video engine or export WAV.";
   AlertWindow::showMessageBoxAsync(MessageBoxIconType::InfoIcon,"PALM - Export chops",msg);
   out.revealToUser();
  });
 }).detach();
}
/*EXPORT-END*/
thread_local bool g_offlineThread=false;
class DetachedVideo;
struct PlaybackDisplay { int pad=-1; double origin=-1, position=-1; bool active=false; };
struct VideoFeed {std::atomic<double> position{-1};std::atomic<bool> alive{true};File folder;bool video=false;};
class Processor final:public AudioProcessor,private Timer {
public:
 std::atomic<int> midiBase{60};
 void setMidiBase(int base){std::lock_guard<std::mutex> g(mu);midiBase.store(base==0?0:60);player.stopAll();deferredCount=0;++revision;}

 Processor():AudioProcessor(BusesProperties().withOutput("Output",AudioChannelSet::stereo(),true)){startTimerHz(5);}
 ~Processor() override{closing=true;stopTimer();shutdownDetached();videoCancel=true;engines.cancel();if(worker.joinable())worker.join();videoCancel=true;if(videoWorker.joinable())videoWorker.join();if(stemWorker.joinable())stemWorker.join();}
 const String getName() const override{return "PALM SAMPLING ENGINE";} bool acceptsMidi()const override{return true;} bool producesMidi()const override{return false;} bool isMidiEffect()const override{return false;} double getTailLengthSeconds()const override{return 0.01;}
 int getNumPrograms()override{return 1;} int getCurrentProgram()override{return 0;}void setCurrentProgram(int)override{}const String getProgramName(int)override{return "Default";}void changeProgramName(int,const String&)override{}
 bool isBusesLayoutSupported(const BusesLayout& l)const override{return l.getMainOutputChannelSet()==AudioChannelSet::stereo()||l.getMainOutputChannelSet()==AudioChannelSet::mono();}
 void prepareToPlay(double sr,int)override{rollMidi.reset(sr);std::lock_guard<std::mutex> g(mu);outRate=sr;player.reset();player.resetStemMix();deferredCount=0;stopRequested=false;}void releaseResources()override{std::lock_guard<std::mutex> g(mu);player.reset();sourceTransport.clear();sourcePlaying=false;preview.store(-1);deferredCount=0;stopRequested=false;}
 void processBlock(AudioBuffer<float>& b,MidiBuffer& midi)override{
  ScopedNoDenormals no; b.clear();if(offlineActive.load()&&!g_offlineThread)return;if(wrapperType==wrapperType_Standalone&&!g_offlineThread)rollMidi.removeNextBlockOfMessages(midi,b.getNumSamples());if(auto* ph=(wrapperType==wrapperType_Standalone?nullptr:getPlayHead()))if(auto p=ph->getPosition()){if(auto bpm=p->getBpm())hostBpm.store(*bpm); if(wasPlaying&&!p->getIsPlaying())stopRequested.store(true);wasPlaying=p->getIsPlaying();hostTransportRunning.store(wasPlaying);}
  std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g&&g_offlineThread)g.lock();if(!g){
   for(const auto event:midi){if(event.numBytes<1||event.numBytes>3)continue;auto msg=event.getMessage();if(!msg.isNoteOn()&&!msg.isNoteOff()&&!msg.isAllNotesOff()&&!msg.isAllSoundOff())continue;if(deferredCount==deferredMidi.size()){deferredCount=0;stopRequested.store(true);break;}deferredMidi[deferredCount++]=msg;}return;
  }if(!media){deferredCount=0;return;}auto& m=*media;auto& source=m.audio;ba::StemMix mix;mix.mask=m.mask;mix.levels=m.stemLevels;if(m.hasStems)for(int k=0;k<4;++k){mix.left[k]=m.stems[k]->channel(0,source.getNumSamples());mix.right[k]=m.stems[k]->channel(1,source.getNumSamples());}auto& s=session.state();if(stopRequested.exchange(false)){player.stopAll();deferredCount=0;}
  const int base=midiBase.load();int pv=preview.exchange(-1);if(!ba::playablePad(s,pv))pv=-1;auto playableNote=[&](const MidiMessage& msg){return msg.isNoteOn()&&ba::playablePad(s,s.bank*128+ba::midiPadOffset(msg.getNoteNumber(),base));};bool midiStart=false;for(size_t i=0;i<deferredCount;++i)if(playableNote(deferredMidi[i])){midiStart=true;break;}for(const auto event:midi)if(event.numBytes>0&&event.numBytes<=3&&playableNote(event.getMessage())){midiStart=true;break;}
  sourceTransport.handleMidi(midiStart,pv>=0);
  if(sourceTransport.engaged){deferredCount=0;player.reset();sourceTransport.render(source.getReadPointer(0),source.getReadPointer(1),source.getNumSamples(),m.rate,outRate,b.getWritePointer(0),b.getNumChannels()>1?b.getWritePointer(1):nullptr,b.getNumSamples());sourcePlaying.store(sourceTransport.playing);playPos.store(sourceTransport.seconds);videoFeed->position.store(sourceTransport.seconds,std::memory_order_relaxed);publishPlayback({});return;}
  sourcePlaying.store(false);
  auto trigger=[&](int note,float v,int explicitPad=-1){int index=explicitPad>=0?explicitPad:s.bank*128+ba::midiPadOffset(note,base);if(index>=0&&index<(int)s.chops.size()){double speed=s.sync?std::clamp(hostBpm.load()/s.bpm,.125,8.):1.;auto chop=s.chops[index];chop.pitch=ba::effectivePitch(s,chop);const auto* map=s.sync&&s.adaptive?&session.analysis().beats:nullptr;if(chop.end>chop.start){player.trigger(note,v,chop,m.rate,outRate,speed,source.getNumSamples()/m.rate,explicitPad>=0?ba::Playback::OneShot:s.playback,s.mono,true,map,hostBpm.load());audioPad=index;}}};
  if(pv>=0)trigger(128+pv,1,pv);int at=0;auto render=[&](int end){if(end<=at)return;player.render(source.getReadPointer(0),source.getReadPointer(1),source.getNumSamples(),b.getWritePointer(0,at),b.getNumChannels()>1?b.getWritePointer(1,at):nullptr,end-at,m.hasStems?&mix:nullptr,std::max(1,(int)std::round(outRate*.01)));at=end;};
  auto applyMidi=[&](const MidiMessage& msg){if(msg.isNoteOn())trigger(msg.getNoteNumber(),msg.getFloatVelocity());else if(msg.isNoteOff())player.off(msg.getNoteNumber());else if(msg.isAllNotesOff()||msg.isAllSoundOff())player.stopAll();};
  for(size_t i=0;i<deferredCount;++i)applyMidi(deferredMidi[i]);deferredCount=0;
  for(const auto meta:midi){int offset=jlimit(0,b.getNumSamples(),meta.samplePosition);render(offset);if(meta.numBytes>0&&meta.numBytes<=3)applyMidi(meta.getMessage());}render(b.getNumSamples());const double position=player.positionSeconds(m.rate);playPos.store(position);videoFeed->position.store(position,std::memory_order_relaxed);auto trace=player.playbackTrace(m.rate);publishPlayback({trace.position>=0?audioPad:-1,trace.origin,trace.position,trace.active});
 }
 void toggleSource(){std::lock_guard<std::mutex> g(mu);if(!media||!ba::sourceControlsReady(media->audio.getNumSamples()/media->rate,busy.load()))return;preview.store(-1);sourceTransport.toggle(media->audio.getNumSamples()/media->rate);sourcePlaying.store(sourceTransport.playing);}
 void seekSource(double t){std::lock_guard<std::mutex> g(mu);if(!media||!ba::sourceControlsReady(media->audio.getNumSamples()/media->rate,busy.load()))return;const bool midiActive=wrapperType!=wrapperType_Standalone&&!sourceTransport.engaged&&player.playbackTrace(media->rate).active;sourceTransport.seek(t,media->audio.getNumSamples()/media->rate);if(midiActive){sourceTransport.engaged=false;return;}playPos.store(sourceTransport.seconds);videoFeed->position.store(sourceTransport.seconds);}
 void restartSource(){std::lock_guard<std::mutex> g(mu);if(!media||!ba::sourceControlsReady(media->audio.getNumSamples()/media->rate,busy.load()))return;preview.store(-1);sourceTransport.rewindPaused();sourcePlaying.store(false);playPos.store(0);videoFeed->position.store(0);}
 bool hasEditor()const override{return true;} AudioProcessorEditor* createEditor()override;
 template<class F> void edit(F f){if(busy.load())return;std::lock_guard<std::mutex> g(mu);if(!media)return;f(session);++revision;}
 void editPitch(int pad,double semitones,bool global){if(busy.load())return;std::lock_guard<std::mutex> g(mu);if(!media)return;if(global)session.setGlobalPitch(semitones);else session.setPitch(pad,semitones);++revision;}
 void generate(ba::Mode mode,int n,double step,double variation){if(busy.exchange(true))return;if(worker.joinable())worker.join();ba::Session copy;int rev;{std::lock_guard<std::mutex> g(mu);if(!media){busy=false;return;}copy=session;rev=revision;if(!stemBusy.load())stemStatus.clear();status="Analyse des points...";}worker=std::thread([this,copy=std::move(copy),rev,mode,n,step,variation]()mutable{try{auto r=copy.generate(mode,n,step,variation);std::lock_guard<std::mutex> g(mu);if(revision==rev){session=std::move(copy);++revision;player.reset();status=String(r.message)+" / "+String(r.changed)+" changed";}}catch(...){std::lock_guard<std::mutex> g(mu);status="Auto Cut failed";}busy=false;});}
 void loadSampleKit(const File& file){if(busy.load())return;MemoryBlock block;if(file.getSize()<=0||file.getSize()>8*1024*1024||!file.loadFileAsData(block)){showStatus("Invalid kit file");return;}auto xml=getXmlFromBinary(block.getData(),(int)block.getSize());if(!xml||!xml->hasTagName("BASample")){showStatus("Invalid kit data");return;}auto exists=[&](const char* attr){auto path=xml->getStringAttribute(attr);return File::isAbsolutePath(path)&&File(path).existsAsFile();};if(!exists("source")&&!exists("originalSource")&&!exists("backupSource")){showStatus("Kit media offline / current sample kept");return;}setStateInformation(block.getData(),(int)block.getSize());}
 void showStatus(const String& text){std::lock_guard<std::mutex> g(mu);if(!stemBusy.load())stemStatus.clear();status=text;}
 void findLoopCandidates(int n,int bars,int page){if(busy.exchange(true))return;if(worker.joinable())worker.join();ba::Session copy;int rev;{std::lock_guard<std::mutex> g(mu);if(!media){busy=false;return;}copy=session;rev=revision;if(!stemBusy.load())stemStatus.clear();status="Finding full loops...";}worker=std::thread([this,copy=std::move(copy),rev,n,bars,page]()mutable{try{auto r=copy.findLoops(n,bars,page);std::lock_guard<std::mutex> g(mu);if(revision==rev){if(r.changed){session=std::move(copy);player.reset();++revision;}status=String(r.message);}}catch(...){showStatus("Loop search failed");}busy=false;});}
 void fixZeroCrossing(int pad,const std::shared_ptr<const Media>& expected){if(busy.load())return;std::lock_guard<std::mutex> g(mu);if(!media||media!=expected||!ba::playablePad(session.state(),pad))return;auto c=session.state().chops[pad];if(ba::zeroCrossing(c,media->audio.getReadPointer(0),media->audio.getReadPointer(1),media->audio.getNumSamples(),media->rate)){session.setRange(pad,c.start,c.end);++revision;status="Zero crossing / cut boundaries adjusted";}else status="No nearby zero crossing / cut kept";}
 void normalizePad(int pad,const std::shared_ptr<const Media>& expected){if(busy.exchange(true))return;if(worker.joinable())worker.join();ba::Chop chop;int rev;{std::lock_guard<std::mutex> g(mu);if(!media||media!=expected||!ba::playablePad(session.state(),pad)||session.state().chops[pad].locked){busy=false;return;}chop=session.state().chops[pad];rev=revision;if(!stemBusy.load())stemStatus.clear();status="Measuring source peak...";}worker=std::thread([this,expected,chop,pad,rev]()mutable{try{chop.gain=ba::normalizedPadGain(chop,expected->audio.getReadPointer(0),expected->audio.getReadPointer(1),expected->audio.getNumSamples(),expected->rate);std::lock_guard<std::mutex> g(mu);if(media==expected&&revision==rev){session.setPadSettings(pad,chop);++revision;status="Source peak normalized / pad gain updated";}}catch(...){showStatus("Normalize failed");}busy=false;});}
 void detectKey(){if(busy.exchange(true))return;if(worker.joinable())worker.join();std::shared_ptr<Media> target;{std::lock_guard<std::mutex> g(mu);target=media;if(!target){busy=false;return;}if(!stemBusy.load())stemStatus.clear();status="Estimating musical key...";}worker=std::thread([this,target]{try{auto k=ba::estimateKey(target->audio.getReadPointer(0),target->audio.getReadPointer(1),target->audio.getNumSamples(),target->rate);const char* names[]={"C","C#","D","D#","E","F","F#","G","G#","A","A#","B"};std::lock_guard<std::mutex> g(mu);if(media==target)status=k.root<0?String("Key not detected"):String("Estimated key: ")+names[k.root]+(k.minor?" minor":" major")+(k.confidence<.08?" / UNCERTAIN":"");}catch(...){showStatus("Key analysis failed");}busy=false;});}
 void exportSourceSlice(int pad,const std::shared_ptr<const Media>& expected,File dest,bool prepareDrag){if(busy.exchange(true))return;if(worker.joinable())worker.join();ba::Chop c;{std::lock_guard<std::mutex> g(mu);if(!media||media!=expected||!ba::playablePad(session.state(),pad)){busy=false;return;}c=session.state().chops[pad];if(!stemBusy.load())stemStatus.clear();status="Exporting original slice WAV...";if(prepareDrag)dragReady=File();}worker=std::thread([this,expected,c,dest,pad,prepareDrag]{try{auto& audio=expected->audio;int n=audio.getNumSamples(),a=(int)std::clamp(std::round(c.start*expected->rate),0.,double(n)),b=(int)std::clamp(std::round(c.end*expected->rate),0.,double(n));if(b<=a)throw std::runtime_error("Empty slice");TemporaryFile tmp(dest);auto stream=tmp.getFile().createOutputStream();if(!stream||!stream->openedOk())throw std::runtime_error("Cannot open WAV");WavAudioFormat fmt;std::unique_ptr<AudioFormatWriter> writer(fmt.createWriterFor(stream.get(),expected->rate,2,24,{},0));if(!writer)throw std::runtime_error("Cannot create WAV writer");stream.release();if(!writer->writeFromAudioSampleBuffer(audio,a,b-a))throw std::runtime_error("WAV write failed");writer.reset();if(!tmp.overwriteTargetFileWithTemporary())throw std::runtime_error("Cannot replace WAV");std::lock_guard<std::mutex> g(mu);if(prepareDrag&&media==expected){dragReady=dest;dragReadyPad=pad;dragReadyIdentity=expected->folder;dragReadyStart=c.start;dragReadyEnd=c.end;}status=prepareDrag?"WAV ready / Alt-drag pad into DAW":"Original slice WAV exported";}catch(...){showStatus("WAV export failed");}busy=false;});}
 File preparedDrag(int pad){std::lock_guard<std::mutex> g(mu);if(!media||dragReadyIdentity!=media->folder||dragReadyPad!=pad||!ba::playablePad(session.state(),pad))return {};const auto& c=session.state().chops[pad];if(c.start!=dragReadyStart||c.end!=dragReadyEnd)return {};return dragReady;}
 void reanalyseTempo(){if(busy.exchange(true))return;if(worker.joinable())worker.join();std::shared_ptr<Media> target;ba::State saved;{std::lock_guard<std::mutex> g(mu);target=media;if(!target){busy=false;return;}saved=session.state();bpmProcessing=true;status="Reanalysing BPM (keeping chops)...";if(!stemBusy.load())stemStatus.clear();}worker=std::thread([this,target,saved=std::move(saved)]()mutable{try{auto a=analyseAudio(target->audio,target->rate,7);if(a.confidence<.08)throw std::runtime_error("Tempo uncertain: original grid preserved");auto cache=cacheFor(*target,true);if(cache!=File()&&cache.createDirectory().wasOk())writeAnalysis(cache.getChildFile("analysis-v7.xml"),*target,a);ba::Session next;if(smartRoundingEnabled())a.bpm=ba::roundedTempo(a);next.reset(a);saved.bpm=a.bpm;saved.phase=a.phase;saved.adaptive=a.beats.size()>1;saved.manualGrid=false;next.restore(saved);{std::lock_guard<std::mutex> g(mu);if(media==target){session=std::move(next);target->analysisVersion=7;player.reset();++revision;status=a.beats.size()>1?"Live grid rebuilt / cuts kept":"Fixed BPM rebuilt / cuts kept";}}}catch(const std::exception& e){std::lock_guard<std::mutex> g(mu);status=String(e.what());}catch(...){std::lock_guard<std::mutex> g(mu);status="Tempo analysis failed";}{std::lock_guard<std::mutex> g(mu);bpmProcessing=false;}busy=false;});}
 bool applyReference(double bpm,const File& expected){
  if(!std::isfinite(bpm)||bpm<40||bpm>240||busy.load())return false;
  std::lock_guard<std::mutex> g(mu);
  if(busy.load()||!media||expected==File()||media->folder!=expected)return false;
  if(std::abs(session.state().bpm-bpm)>1e-9||session.state().adaptive)session.setTempo(bpm);
  status="Reference BPM applied: "+String(bpm,2)+" / existing chops kept";++revision;return true;
 }
 bool isImportBusy() const {return busy.load();}
 void load(File file,std::optional<ba::State> saved={},bool originalQuality=true,int savedMask=15,bool restoreStems=false,ba::StemLevels savedLevels=ba::defaultStemLevels,int analysisVersion=7){
  if(!saved&&!busy.load()){std::lock_guard<std::mutex> g(mu);pendingRestore.reset();}
  if(saved&&file.existsAsFile()&&file.hasFileExtension("mp4;mov;mkv;avi;webm;m4v;m4a")&&!ba_install::videoTool().existsAsFile()){std::lock_guard<std::mutex> g(mu);pendingRestore=Pending{file,*saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion};status="Install video engine to restore saved sample";++revision;return;}
  if(busy.exchange(true)){if(saved){std::lock_guard<std::mutex> g(mu);pendingRestore=Pending{file,*saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion};}return;}if(worker.joinable())worker.join();{std::lock_guard<std::mutex> g(mu);if(!stemBusy.load())stemStatus.clear();bpmProcessing=true;status="Import / analysis...";}
  worker=std::thread([this,file,saved,originalQuality,savedMask,restoreStems,savedLevels,analysisVersion]{try{
    videoCancel=true;if(videoWorker.joinable())videoWorker.join();if(closing.load()){{std::lock_guard<std::mutex> g(mu);bpmProcessing=false;}busy=false;return;}videoCancel=false;videoCacheProgress.store(-1);
    if(!file.existsAsFile())throw std::runtime_error("Source file missing");auto m=std::make_shared<Media>();m->original=file;m->analysisVersion=analysisVersion;m->mask=savedMask&15;m->stemLevels=savedLevels;auto store=mediaStore();if(isStoredMedia(file)){m->persistent=file;}else{if(store.createDirectory().failed())throw std::runtime_error("Selected cache disk unavailable - change Storage settings");auto dir=store.getChildFile(Uuid().toString());if(dir.createDirectory().wasOk()){auto dst=dir.getChildFile(file.getFileName());if(file.copyFileTo(dst)&&dst.getSize()==file.getSize())m->persistent=dst;}}auto root=store.getSiblingFile("Scratch");if(root.createDirectory().failed())root=File::getSpecialLocation(File::tempDirectory).getChildFile("BASample");root.createDirectory();m->folder=root.getChildFile(Uuid().toString());if(m->folder.createDirectory().failed())throw std::runtime_error("Cannot create cache");
    auto cache=cacheFor(*m,analysisVersion>=2);if(cache!=File()&&cache.createDirectory().failed())cache=File();AudioFormatManager fm;fm.registerBasicFormats();std::unique_ptr<AudioFormatReader> rd(fm.createReaderFor(file));bool video=file.hasFileExtension("mp4;mov;mkv;avi;webm;m4v");
    m->bpmQuery=embeddedBpmTitle(rd.get());if(saved){std::lock_guard<std::mutex> g(mu);if(lastRestoredState){auto title=cleanBpmTitle(lastRestoredState->getStringAttribute("bpmQuery"));if(title.isNotEmpty())m->bpmQuery=title;}}if(isStoredMedia(file)&&file.getParentDirectory().getFileName().startsWith("youtube-")){auto t=file.getSiblingFile("title.txt");if(t.existsAsFile()&&t.getSize()<16384){auto title=cleanBpmTitle(t.loadFileAsString());if(title.isNotEmpty())m->bpmQuery=title;}}
    const bool onlineCompact=isStoredMedia(file)&&file.getParentDirectory().getFileName().startsWith("youtube-")&&((file.getFileName().startsWith("compact-1080-")&&file.hasFileExtension("mp4"))||((file.getFileName().startsWith("fast-480-")||file.getFileName().startsWith("fast-720-"))&&file.hasFileExtension("mkv")));
    auto decodedCache=cache!=File()?cache.getChildFile("audio.wav"):File();if(!video&&decodedCache.existsAsFile()){if(auto* cachedReader=fm.createReaderFor(decodedCache))rd.reset(cachedReader);}
    if(video||!rd){auto wav=m->folder.getChildFile("audio.wav");auto cached=cache!=File()?cache.getChildFile("audio.wav"):File();if(cached.existsAsFile())rd.reset(fm.createReaderFor(cached));if(!cached.existsAsFile()||!rd||rd->lengthInSamples<2){if(!ffmpeg({"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",file.getFullPathName(),"-map","0:a:0","-vn","-ac","2","-ar","44100","-t","300","-c:a","pcm_s16le",wav.getFullPathName()},120000))throw std::runtime_error("FFmpeg import failed - ENGINES / Install video engine, then reopen");rd.reset(fm.createReaderFor(wav));}}
    if(m->bpmQuery.isEmpty())m->bpmQuery=embeddedBpmTitle(rd.get());if(m->bpmQuery.isEmpty())m->bpmQuery=cleanBpmTitle(file.getFileNameWithoutExtension());
    if(!rd||rd->sampleRate<1000||rd->sampleRate>192000||rd->lengthInSamples<2)throw std::runtime_error("Unsupported or empty audio");m->rate=rd->sampleRate;int length=(int)std::min<int64>(rd->lengthInSamples,(int64)(m->rate*300));m->audio.setSize(2,length);if(!rd->read(&m->audio,0,length,0,true,true))throw std::runtime_error("Audio decode failed");if(rd->numChannels==1)m->audio.copyFrom(1,0,m->audio,0,0,length);
    rd.reset();m->folder.getChildFile("audio.wav").deleteFile();
    // Analysis at ~12 kHz. Downsample by averaging; never on the audio callback.
    const char* analysisName=analysisVersion>=7?"analysis-v7.xml":analysisVersion>=6?"analysis-v6.xml":analysisVersion>=5?"analysis-v5.xml":analysisVersion>=4?"analysis-v4.xml":analysisVersion>=3?"analysis-v3.xml":"analysis.xml";ba::Analysis a;bool analysisHit=cache!=File()&&readAnalysis(cache.getChildFile(analysisName),*m,a,length/m->rate);if(!analysisHit){a=analyseAudio(m->audio,m->rate,analysisVersion);auto* l=m->audio.getReadPointer(0);auto* r=m->audio.getReadPointer(1);
    m->overview.resize(1200);m->bands.resize(1200);float low=0,mid=0;float lowA=1-std::exp(-2*3.14159265*180/m->rate),midA=1-std::exp(-2*3.14159265*2200/m->rate);for(int i=0;i<1200;++i){int begin=(int)((int64)i*length/1200),end=(int)((int64)(i+1)*length/1200);float peak=0;for(int j=begin;j<end;++j){peak=std::max(peak,std::max(std::abs(l[j]),std::abs(r[j])));float x=(l[j]+r[j])*.5f;low+=lowA*(x-low);mid+=midA*(x-mid);m->bands[i][0]+=low*low;m->bands[i][1]+=(mid-low)*(mid-low);m->bands[i][2]+=(x-mid)*(x-mid);}m->overview[i]=peak;}if(cache!=File())writeAnalysis(cache.getChildFile(analysisName),*m,a);}
    m->originalQuality=originalQuality&&!onlineCompact;auto videoCache=cache!=File()?cache.getChildFile(onlineCompact?"video-online":originalQuality?"video-hq":"video-light"):File();
    if(video&&videoCache!=File()){
     auto complete=[](const File& dir){return dir.getChildFile("complete.txt").existsAsFile()&&dir.getChildFile("frame_000000.jpg").existsAsFile();};
     if(complete(videoCache)){m->video=true;m->videoFolder=videoCache;}
     else if(videoCache.isDirectory())for(const auto& dir:videoCache.findChildFiles(File::findDirectories,false,"generation-*"))if(complete(dir)){m->video=true;m->videoFolder=dir;break;}
    }
    bool stemsMissing=false;if(restoreStems){try{if(!m->persistent.existsAsFile())throw std::runtime_error("No saved media");readStems(*m,m->persistent.getSiblingFile("stems"),savedMask,m->audio.getNumSamples(),m->folder);m->stemsCached=true;}catch(...){m->hasStems=false;stemsMissing=true;}}ba::Session next;if(!saved&&smartRoundingEnabled())a.bpm=ba::roundedTempo(a);next.reset(a);if(saved){auto restored=*saved;for(auto& c:restored.chops)c.locked=false;next.restore(std::move(restored));}else next.generate(ba::Mode::Find,32,1.);
    std::shared_ptr<Media> old;{std::lock_guard<std::mutex> g(mu);old=std::move(media);media=m;stemStatus.clear();session=std::move(next);lastRestoredState.reset();++revision;player.reset();player.resetStemMix();sourceTransport.clear();sourcePlaying=false;preview.store(-1);audioPad=-1;publishPlayback({});playPos=-1;videoFeed->position.store(-1,std::memory_order_relaxed);status=video&&!media->video?"Audio ready / preparing video cache":(a.confidence<.25?"Tempo uncertain: correct manually":(media->originalQuality?"Ready / original-size HQ preview 24 fps":"Ready / light preview 24 fps"));if(stemsMissing)status="Audio ready / saved stems unavailable";else if(!media->persistent.existsAsFile())status="Ready / media backup failed: keep original";}old.reset();rememberSample(m->persistent.existsAsFile()?m->persistent:file);
    if(video&&!m->video&&!closing.load()){videoCacheProgress.store(0);videoWorker=std::thread([this,m,file,originalQuality,videoCache,onlineCompact]{try{
      auto frames=m->folder.getChildFile("video");bool persistentFrames=false;
      if(videoCache!=File()&&videoCache.createDirectory().wasOk()&&videoCache.getBytesFreeOnVolume()>int64(1024)*1024*1024){auto candidate=videoCache.getChildFile("generation-"+Uuid().toString());if(candidate.createDirectory().wasOk()){frames=candidate;persistentFrames=true;m->uncommittedVideoFolder=frames;}}
      if(frames.createDirectory().failed())throw std::runtime_error("Cannot create video cache");
      bool published=false;auto publish=[&]{if(published||videoCancel.load()||!frames.getChildFile("frame_000000.jpg").existsAsFile())return;std::lock_guard<std::mutex> g(mu);if(media==m&&!videoCancel.load()){m->video=true;m->videoFolder=frames;published=true;}};
      StringArray args={"-nostdin","-hide_banner","-loglevel","error","-y","-threads","2","-i",file.getFullPathName(),"-map","0:v:0","-an","-filter_threads","2","-vf",onlineCompact?"fps=24,scale=w='min(1280,iw)':h='min(720,ih)':force_original_aspect_ratio=decrease:force_divisible_by=2":originalQuality?"fps=24":"fps=24,scale=w='min(960,iw)':h=-2","-t","300","-c:v","mjpeg","-threads","2","-q:v",onlineCompact?"8":originalQuality?"2":"5","-start_number","0","-atomic_writing","1",frames.getChildFile("frame_%06d.jpg").getFullPathName()};auto report=m->folder.getChildFile("video-progress.txt");bool ok=ffmpegVideoProgress(args,report,m->audio.getNumSamples()/m->rate,videoCancel,videoCacheProgress,publish)&&frames.getChildFile("frame_000000.jpg").existsAsFile();report.deleteFile();
      if(ok&&persistentFrames&&frames.getChildFile("complete.txt").replaceWithText("PALM video cache / 24 fps\n"))m->uncommittedVideoFolder=File();
      if(!ok&&persistentFrames)frames.deleteRecursively();
      {std::lock_guard<std::mutex> g(mu);if(media==m&&!videoCancel.load()){m->video=ok;m->videoFolder=ok?frames:File();status=ok?"Ready / video cache available (100%)":"Audio ready / video proxy unavailable";videoCacheProgress.store(ok?100:-1);}}
    }catch(...){std::lock_guard<std::mutex> g(mu);if(media==m&&!videoCancel.load()){m->video=false;m->videoFolder=File();status="Audio ready / video cache failed";videoCacheProgress.store(-1);}}});}
   }catch(const std::exception&e){std::lock_guard<std::mutex> g(mu);status=String(e.what());}catch(...){std::lock_guard<std::mutex> g(mu);status="Unknown import error";}if(videoCacheProgress.load()>=0&&!videoWorker.joinable())videoCacheProgress.store(-1);{std::lock_guard<std::mutex> g(mu);bpmProcessing=false;}busy=false;});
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
      checkCancel();
      auto memoryOK=[](uint64_t reserve){
#if JUCE_WINDOWS
       MEMORYSTATUSEX ms{};ms.dwLength=sizeof(ms);return !GlobalMemoryStatusEx(&ms)||(ms.ullAvailPhys>=reserve&&ms.ullAvailPageFile>=reserve);
#else
       (void)reserve;return true;
#endif
      };
      const int processingMode=ba_install::stemMode();
      const bool lowRequested=processingMode==3;
      const bool low=lowRequested||!memoryOK(3ull*1024*1024*1024)
#if JUCE_MAC
       ||(processingMode==1&&SystemStats::getMemorySizeInMegabytes()<=16384)
#endif
       ;
      auto runNative=[&](const String& mode){
       checkCancel();if(!memoryOK(384ull*1024*1024))throw std::runtime_error("AI cannot start: system memory critically low");
       auto fastExe=exe;
#if JUCE_WINDOWS
       fastExe=ba_install::assets().getChildFile("ai/ba_stems_native.exe");if(!fastExe.existsAsFile())throw std::runtime_error("Updated AI runtime missing: reinstall PALM");
#endif
       if(out.isDirectory()&&!out.deleteRecursively())throw std::runtime_error("Cannot reset stem output");progress.deleteFile();
       report("AI stems: "+mode+" starting...");ChildProcess child;StringArray cmd={fastExe.getFullPathName(),wav.getFullPathName(),out.getFullPathName(),progress.getFullPathName(),log.getFullPathName(),model.getFullPathName(),mode};if(!child.start(cmd,0))throw std::runtime_error("Cannot start isolated stem engine");int ticks=0,pressure=0;String last;
       while(!child.waitForProcessToFinish(250)){
        if(closing.load()||stemCancel.load()||++ticks>14400){child.kill();child.waitForProcessToFinish(2000);throw std::runtime_error("Stem analysis cancelled / timed out");}
        if(!memoryOK(256ull*1024*1024)){if(++pressure>=8){child.kill();child.waitForProcessToFinish(2000);report("AI stopped under critical memory pressure");return false;}}else pressure=0;
        if(ticks%4==0){auto text=progress.loadFileAsString().trim();if(text.isNotEmpty()&&text!=last){last=text;report("AI stems: "+text);}}
       }return child.getExitCode()==0;};
      bool gpu=false;
#if JUCE_WINDOWS
      gpu=(processingMode==1&&!low)||(processingMode==4&&memoryOK(1024ull*1024*1024));
#endif
      String mode=gpu?"gpu":low?"low":"cpu";bool ok=runNative(mode);if(!ok&&gpu){checkCancel();report("AI stems: GPU failed, retrying CPU...");mode=memoryOK(3ull*1024*1024*1024)?"cpu":"low";ok=runNative(mode);}if(!ok&&mode!="low"){checkCancel();report("AI stems: retrying low memory...");ok=runNative("low");}if(!ok)throw std::runtime_error("Native stems failed: open latest stem log");folder=out;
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
 bool refreshSnapshot(Snapshot& x,int& lastRevision){std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g)return false;bool active=busy.load(),stemsActive=stemBusy.load();auto visibleStatus=stemStatus.isNotEmpty()?stemStatus:status;if(lastRevision==revision&&x.status==visibleStatus&&x.busy==active&&x.bpmProcessing==bpmProcessing&&x.stemBusy==stemsActive&&(!media||x.video==media->video)&&(!media||(x.mask==media->mask&&x.hasStems==media->hasStems&&x.stemLevels==media->stemLevels)))return false;Snapshot next;next.status=visibleStatus;next.busy=active;next.bpmProcessing=bpmProcessing;next.stemBusy=stemsActive;next.state=session.state();next.undo=session.canUndo();next.redo=session.canRedo();if(media){next.waveMedia=media;next.filename=media->original.getFileName();next.bpmQuery=media->bpmQuery;next.overview=media->overview;next.bands=media->bands;next.duration=session.analysis().duration;next.confidence=session.analysis().confidence;next.beats=session.analysis().beats;next.tempoAlternatives=session.analysis().tempoAlternatives;next.leadIn=session.analysis().leadIn;next.video=media->video;next.originalQuality=media->originalQuality;next.folder=media->videoFolder;next.identity=media->folder;next.hasStems=media->hasStems;next.mask=media->mask;next.stemLevels=media->stemLevels;}x=std::move(next);lastRevision=revision;return true;}

 void rememberEditorSize(int w,int h){if(w>=680&&h>=480)editorSize.store((std::clamp(w,680,1320)<<16)|std::clamp(h,480,900));}
 std::array<int,2> rememberedEditorSize()const{const int v=editorSize.load();return {{v>>16,v&65535}};}
 void getStateInformation(MemoryBlock& dest)override{std::lock_guard<std::mutex> g(mu);XmlElement root("BASample");root.setAttribute("midiBase",midiBase.load());auto dims=rememberedEditorSize();if(lastRestoredState){auto copy=*lastRestoredState;copy.setAttribute("midiBase",midiBase.load());copy.setAttribute("editorWidth",dims[0]);copy.setAttribute("editorHeight",dims[1]);copyXmlToBinary(copy,dest);return;}root.setAttribute("editorWidth",dims[0]);root.setAttribute("editorHeight",dims[1]);if(media){root.setAttribute("analysisVersion",media->analysisVersion);root.setAttribute("source",media->persistent.existsAsFile()?media->persistent.getFullPathName():media->original.getFullPathName());root.setAttribute("originalSource",media->original.getFullPathName());if(media->persistent.existsAsFile())root.setAttribute("backupSource",media->persistent.getFullPathName());root.setAttribute("stemsSaved",media->hasStems&&media->stemsCached&&media->persistent.existsAsFile());root.setAttribute("stemMask",media->mask);for(int k=0;k<4;++k)root.setAttribute("stemLevel"+String(k),(double)media->stemLevels[k]);root.setAttribute("originalQuality",media->originalQuality);root.setAttribute("bpmQuery",media->bpmQuery);}auto&s=session.state();root.setAttribute("globalPitch",s.globalPitch);root.setAttribute("adaptive",s.adaptive);root.setAttribute("bpm",s.bpm);root.setAttribute("phase",s.phase);root.setAttribute("manualGrid",s.manualGrid);root.setAttribute("sync",s.sync);root.setAttribute("gate",s.gate);root.setAttribute("playback",(int)s.playback);root.setAttribute("mono",s.mono);root.setAttribute("snap",s.snap);root.setAttribute("bank",s.bank);for(auto c:s.chops){auto* e=root.createNewChildElement("cut");e->setAttribute("start",c.start);e->setAttribute("end",c.end);e->setAttribute("lock",c.locked);e->setAttribute("reverse",c.reverse);e->setAttribute("gain",(double)c.gain);e->setAttribute("pitch",c.pitch);e->setAttribute("customRange",c.customRange);e->setAttribute("reverseSlice",c.reverseSlice);e->setAttribute("pan",(double)c.pan);e->setAttribute("attackMs",c.attackMs);e->setAttribute("releaseMs",c.releaseMs);e->setAttribute("padStemMask",c.stemMask);e->setAttribute("choke",c.choke);}copyXmlToBinary(root,dest);}
 void setStateInformation(const void* data,int size)override{auto root=getXmlFromBinary(data,size);if(!root||!root->hasTagName("BASample"))return;setMidiBase(root->getIntAttribute("midiBase",0));rememberEditorSize(std::clamp(root->getIntAttribute("editorWidth",1050),680,1320),std::clamp(root->getIntAttribute("editorHeight",650),480,900));String path=root->getStringAttribute("source");if(path.isEmpty())return;ba::State s;s.globalPitch=root->getDoubleAttribute("globalPitch",0);s.adaptive=root->getBoolAttribute("adaptive",false);s.bpm=root->getDoubleAttribute("bpm",120);s.phase=root->getDoubleAttribute("phase",0);s.manualGrid=root->getBoolAttribute("manualGrid",false);s.sync=root->getBoolAttribute("sync",true);s.gate=root->getBoolAttribute("gate",true);s.playback=static_cast<ba::Playback>(jlimit(0,3,root->getIntAttribute("playback",s.gate?3:2)));s.mono=root->getBoolAttribute("mono",!root->hasAttribute("playback")?false:true);s.snap=root->getBoolAttribute("snap",true);s.bank=root->getIntAttribute("bank",0);for(auto* e:root->getChildIterator()){if(e->hasTagName("cut")&&s.chops.size()<1024)s.chops.push_back({e->getDoubleAttribute("start"),e->getDoubleAttribute("end"),e->getBoolAttribute("lock"),e->getBoolAttribute("reverse"),(float)e->getDoubleAttribute("gain",1),e->getDoubleAttribute("pitch",0),e->getBoolAttribute("customRange",false),e->getBoolAttribute("reverseSlice",false),(float)e->getDoubleAttribute("pan",0),e->getDoubleAttribute("attackMs",-1),e->getDoubleAttribute("releaseMs",-1),e->getIntAttribute("padStemMask",-1),e->getIntAttribute("choke",0)});}{std::lock_guard<std::mutex> g(mu);lastRestoredState=std::make_unique<XmlElement>(*root);}File original(path);if(!original.existsAsFile()){auto alternate=root->getStringAttribute("originalSource");if(alternate.isNotEmpty()&&File(alternate).existsAsFile())original=File(alternate);}auto backup=root->getStringAttribute("backupSource");File use=backup.isNotEmpty()&&File(backup).existsAsFile()?File(backup):original;load(use,s,root->getBoolAttribute("originalQuality",true),jlimit(0,15,root->getIntAttribute("stemMask",15)),root->getBoolAttribute("stemsSaved",false),[&]{ba::StemLevels levels;for(int k=0;k<4;++k)levels[k]=ba::sanitizeStemLevel((float)root->getDoubleAttribute("stemLevel"+String(k),1.));return levels;}(),jlimit(1,7,root->getIntAttribute("analysisVersion",1)));}
 std::atomic<int> videoCacheProgress{-1};
 // All window access is on the JUCE message thread. The independent feed survives delayed destruction.
 std::shared_ptr<DetachedVideo> detachedWindow;
 std::shared_ptr<VideoFeed> videoFeed=std::make_shared<VideoFeed>();
 void refreshVideoFeed(){std::unique_lock<std::mutex> g(mu,std::try_to_lock);if(!g)return;videoFeed->video=media&&media->video;videoFeed->folder=videoFeed->video?media->videoFolder:File();}
 void shutdownDetached();
 int audioPad=-1;std::atomic<unsigned int> playbackSequence{0};std::atomic<int> playbackPad{-1};std::atomic<double> playbackOrigin{-1},playbackPosition{-1};std::atomic<bool> playbackActive{false};
 void publishPlayback(PlaybackDisplay v){playbackSequence.fetch_add(1);playbackPad.store(v.pad);playbackOrigin.store(v.origin);playbackPosition.store(v.position);playbackActive.store(v.active);playbackSequence.fetch_add(1);}
 bool readPlayback(PlaybackDisplay& v)const{auto a=playbackSequence.load();if(a&1u)return false;PlaybackDisplay next{playbackPad.load(),playbackOrigin.load(),playbackPosition.load(),playbackActive.load()};if(a!=playbackSequence.load())return false;v=next;return true;}
 bool exportData(AudioBuffer<float>& a,double& rate,std::vector<ba::Chop>& chops,String& name){std::lock_guard<std::mutex> g(mu);if(!media)return false;a=media->audio;rate=media->rate;chops=session.state().chops;name=media->original.getFileNameWithoutExtension();return a.getNumSamples()>0;}
 std::atomic<bool> offlineActive{false};std::shared_ptr<FileChooser> exportChooser;
 bool renderLoop(const std::vector<ba_roll::Note>& notes,int bars,AudioBuffer<float>& out){
  const double sr=outRate>1000?outRate:getSampleRate();if(sr<1000||bars<1)return false;
  const double bpmNow=std::clamp(hostBpm.load(),20.,300.);
  const int total=std::max(64,(int)std::lround(bars*4.0*60.0/bpmNow*sr));
  struct Ev{int pos;MidiMessage m;};std::vector<Ev> ev;
  for(auto& n:notes){const int on=(int)std::lround(n.start*60.0/bpmNow*sr);if(on<0||on>=total)continue;const int off=std::min(total-1,on+std::max(1,(int)std::lround(n.len*60.0/bpmNow*sr*0.98)));ev.push_back({on,MidiMessage::noteOn(1,n.pitch,(uint8)jlimit(1,127,n.vel))});ev.push_back({off,MidiMessage::noteOff(1,n.pitch)});}
  std::stable_sort(ev.begin(),ev.end(),[](const Ev& a,const Ev& c){return a.pos<c.pos;});
  offlineActive.store(true);
  {std::lock_guard<std::mutex> g(mu);if(!media){offlineActive.store(false);return false;}sourceTransport.yield();player.stopAll();deferredCount=0;}
  g_offlineThread=true;
  const int blk=64;AudioBuffer<float> b(2,blk);
  {MidiBuffer mb;mb.addEvent(MidiMessage::allNotesOff(1),0);processBlock(b,mb);}
  out.setSize(2,total);out.clear();size_t k=0;
  for(int pos=0;pos<total;pos+=blk){const int n=std::min(blk,total-pos);b.setSize(2,n,false,false,true);b.clear();MidiBuffer mb;while(k<ev.size()&&ev[k].pos<pos+n){mb.addEvent(ev[k].m,std::max(0,ev[k].pos-pos));++k;}processBlock(b,mb);for(int c=0;c<2;++c)out.copyFrom(c,pos,b,c,0,n);}
  {MidiBuffer mb;mb.addEvent(MidiMessage::allNotesOff(1),0);b.setSize(2,blk,false,false,true);b.clear();processBlock(b,mb);}
  g_offlineThread=false;offlineActive.store(false);return true;
 }
 void exportLoopAsync(int fmt,std::vector<ba_roll::Note> notes,int bars){
  if(notes.empty()){AlertWindow::showMessageBoxAsync(MessageBoxIconType::WarningIcon,"PALM - Export loop","The piano roll is empty.");return;}
  {std::lock_guard<std::mutex> g(mu);if(!media){AlertWindow::showMessageBoxAsync(MessageBoxIconType::WarningIcon,"PALM - Export loop","Load a sample first.");return;}}
  exportChooser=std::make_shared<FileChooser>("Save the loop as",File::getSpecialLocation(File::userMusicDirectory).getChildFile("PALM loop "+String(bars)+" bars.wav"),"*.wav");
  exportChooser->launchAsync(FileBrowserComponent::saveMode|FileBrowserComponent::canSelectFiles|FileBrowserComponent::warnAboutOverwriting,[this,fmt,notes=std::move(notes),bars](const FileChooser& fc){
   const File chosen=fc.getResult();if(chosen==File())return;
   const File base=chosen.withFileExtension("");
   std::thread([this,fmt,notes,bars,base]{
    AudioBuffer<float> out;
    if(!renderLoop(notes,bars,out)){MessageManager::callAsync([]{AlertWindow::showMessageBoxAsync(MessageBoxIconType::WarningIcon,"PALM - Export loop","The render failed.");});return;}
    const double rate=outRate>1000?outRate:getSampleRate();
    const bool wav=fmt==1||fmt==3,mp3=fmt==2||fmt==3;
    const File wavFile(base.getFullPathName()+".wav"),tmpFile(base.getFullPathName()+".tmp.wav"),mp3File(base.getFullPathName()+".mp3");
    const File src=wav?wavFile:tmpFile;
    bool ok=writeFloatWav(src,out,rate);int mp3Failed=0;
    if(ok&&mp3){StringArray a;a.add("-y");a.add("-i");a.add(src.getFullPathName());a.add("-codec:a");a.add("libmp3lame");a.add("-b:a");a.add("320k");a.add(mp3File.getFullPathName());if(!ffmpeg(a,120000))mp3Failed=1;}
    if(!wav)tmpFile.deleteFile();
    const File shown=wav?wavFile:mp3File;
    MessageManager::callAsync([shown,ok,mp3Failed]{
     String msg=ok?String("Loop exported:\n")+shown.getFullPathName():String("The file could not be written.");
     if(ok&&mp3Failed>0)msg<<"\n\nMP3 failed: the MP3 encoder (ffmpeg) is unavailable. Install the video engine or export WAV.";
     AlertWindow::showMessageBoxAsync(ok?MessageBoxIconType::InfoIcon:MessageBoxIconType::WarningIcon,"PALM - Export loop",msg);
     if(ok)shown.revealToUser();
    });
   }).detach();
  });
 }
 MidiMessageCollector rollMidi;std::unique_ptr<ba_roll::RollWindow> rollWindow;std::atomic<double> hostBpm{120},playPos{-1};std::atomic<int> preview{-1};std::atomic<bool> stopRequested{false},sourcePlaying{false},hostTransportRunning{false};
private:
 void timerCallback()override{servicePending();refreshVideoFeed();}
 std::atomic<int> editorSize{(1050<<16)|650};
 std::array<MidiMessage,256> deferredMidi{};size_t deferredCount=0;
 File dragReady,dragReadyIdentity;int dragReadyPad=-1;double dragReadyStart=0,dragReadyEnd=0;std::mutex mu;std::unique_ptr<XmlElement> lastRestoredState;std::shared_ptr<Media> media;ba::Session session;ba::Player player;ba::SourceTransport sourceTransport;std::thread worker,stemWorker,videoWorker;std::atomic<bool> videoCancel{false};std::atomic<bool> busy{false},closing{false},stemBusy{false},stemCancel{false};String stemStatus;bool bpmProcessing=false;int revision=0;double outRate=44100;bool wasPlaying=false;String status="Open MP3 / MP4 / WAV";struct Pending{File file;ba::State state;bool quality;int mask;bool stems;ba::StemLevels levels;int modern;};std::optional<Pending> pendingRestore;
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
  {std::lock_guard<std::mutex> g(mu);if(closing)return;if(version==epoch){if(!im.isValid()&&last&&*last==r)last.reset();ready=Result{std::move(r),std::move(im)};}}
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
  for(auto* b:{&install,&videoOnlyInstall,&cancel,&later,&browse,&useDefault}){addAndMakeVisible(*b);b->setWantsKeyboardFocus(false);b->setMouseClickGrabsKeyboardFocus(false);}
#if JUCE_WINDOWS
  processing.addItem("AUTO / adaptive",1);processing.addItem("GPU / DirectML preferred",4);
#else
  processing.addItem("AUTO / adaptive CPU",1);
#endif
  processing.addItem("PERFORMANCE / CPU",2);processing.addItem("LOW MEMORY / CPU",3);processing.setWantsKeyboardFocus(false);processing.setMouseClickGrabsKeyboardFocus(false);addAndMakeVisible(processing);
  processing.onChange=[this]{if(!ba_install::setStemMode(processing.getSelectedId())){processing.setSelectedId(ba_install::stemMode(),dontSendNotification);warning("Cannot save STEM processing mode.");}};
  install.onClick=[this]{if(!saveChoices())return;installer.start(true,true);refresh();};
  videoOnlyInstall.onClick=[this]{if(!saveChoices())return;installer.start(false,true);refresh();};
  cancel.onClick=[this]{installer.cancel();};later.onClick=[this]{if(!saveChoices())return;setVisible(false);};
  browse.onClick=[this]{if(installer.running()||choosing)return;choosing=true;refresh();chooser=std::make_unique<FileChooser>("Choose a disk or folder for PALM cache",mediaStore().getParentDirectory());Component::SafePointer<FirstLaunch> safe(this);chooser->launchAsync(FileBrowserComponent::openMode|FileBrowserComponent::canSelectDirectories,[safe](const FileChooser& c){if(!safe.getComponent())return;auto* self=safe.getComponent();self->choosing=false;if(c.getResult()!=File()&&!selectMediaStore(c.getResult().getChildFile("PALM Cache/Media")))self->warning("Cannot write to this cache location.");self->refresh();});};
  useDefault.onClick=[this]{if(!selectMediaStore(defaultMediaStore()))warning("Cannot save default cache location.");refresh();};
  setAlwaysOnTop(true);refresh();
 }
 void show(){processing.setSelectedId(ba_install::stemMode(),dontSendNotification);setVisible(true);toFront(false);refresh();}
 void refresh(){const bool running=installer.running(),ready=ba_install::allReady(),videoReady=ba_install::videoTool().existsAsFile();auto message=installer.message();int n=ready&&!running?100:std::min(99,installer.percent());lastRunning=running;lastReady=ready;lastMessage=message;lastPercent=n;install.setButtonText(!running&&n>0&&!ready?"RETRY / RESUME":"INSTALL ALL");install.setEnabled(!running&&!ready&&!choosing);videoOnlyInstall.setEnabled(!running&&!videoReady&&!choosing);cancel.setEnabled(running);later.setEnabled(!running&&!choosing);later.setButtonText(ready?"CONTINUE":"LATER");browse.setEnabled(!running&&!choosing);useDefault.setEnabled(!running&&!choosing);processing.setEnabled(!running&&!choosing);if(!processing.isPopupActive())processing.setSelectedId(ba_install::stemMode(),dontSendNotification);repaint();}
 void resized()override{auto r=getLocalBounds().reduced(18);r.removeFromTop(30+23+23+20+20);auto cacheRow=r.removeFromTop(30);useDefault.setBounds(cacheRow.removeFromRight(88).reduced(2));browse.setBounds(cacheRow.removeFromRight(92).reduced(2));r.removeFromTop(20);processing.setBounds(r.removeFromTop(30).reduced(2));auto row=getLocalBounds().reduced(18).removeFromBottom(34);auto w=row.getWidth()/4;install.setBounds(row.removeFromLeft(w).reduced(2));videoOnlyInstall.setBounds(row.removeFromLeft(w).reduced(2));cancel.setBounds(row.removeFromLeft(w).reduced(2));later.setBounds(row.reduced(2));}
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));g.setColour(Colour(0xff646464));g.drawRect(getLocalBounds(),1);auto r=getLocalBounds().reduced(18);g.setFont(TerminalLook::mono(18.f));g.setColour(Colour(0xff55ed48));g.drawFittedText("~/ PALM // FIRST LAUNCH",r.removeFromTop(30),Justification::centredLeft,1);g.setFont(TerminalLook::mono(12.f));g.setColour(Colours::white);g.drawFittedText("FFMPEG      "+String(ba_install::videoTool().existsAsFile()?"[READY]":"[MISSING]"),r.removeFromTop(23),Justification::centredLeft,1);g.drawFittedText("AI RUNTIME  "+String(ba_install::internalReady()?"[READY]":"[MISSING]"),r.removeFromTop(23),Justification::centredLeft,1);g.setColour(Colour(0xffaaaaaa));g.drawFittedText("Optional AI model: 90.6 MB // same model in all modes",r.removeFromTop(20),Justification::centredLeft,1);g.setColour(Colour(0xff55ed48));g.drawFittedText("MEDIA / VIDEO / STEM CACHE LOCATION",r.removeFromTop(20),Justification::centredLeft,1);g.setColour(Colours::white);auto path=r.removeFromTop(30);path.removeFromRight(180);g.drawFittedText(mediaStore().getFullPathName(),path.reduced(2),Justification::centredLeft,2);g.setColour(Colour(0xff55ed48));g.drawFittedText("AI STEM PROCESSING MODE",r.removeFromTop(20),Justification::centredLeft,1);r.removeFromTop(30);g.setColour(Colour(0xffaaaaaa));g.drawFittedText("LOW MEMORY may take longer. GPU falls back to CPU.",r.removeFromTop(20),Justification::centredLeft,1);g.setColour(Colour(0xff55ed48));g.setFont(TerminalLook::mono(24.f));g.drawText(String(std::max(0,lastPercent))+"%",r.removeFromTop(32),Justification::centredLeft);auto bar=r.removeFromTop(8);g.setColour(Colour(0xff303030));g.fillRect(bar);g.setColour(Colour(0xff55ed48));g.fillRect(bar.withWidth(bar.getWidth()*std::max(0,lastPercent)/100));r.removeFromTop(8);g.setColour(Colours::white);g.setFont(TerminalLook::mono(12.f));g.drawFittedText(lastReady&&!lastRunning?"[OK] All engines ready":lastMessage.isEmpty()?"[WAIT] Choose your settings before installing":lastMessage,r.removeFromTop(40),Justification::centredLeft,2);}
private:
 void warning(const String& text){AlertWindow::showMessageBoxAsync(AlertWindow::WarningIcon,"PALM",text);}
 bool saveChoices(){if(!ba_install::setStemMode(processing.getSelectedId())||!ba_install::rememberSetup()){warning("Cannot save setup preferences.");return false;}return true;}
 ba_install::Installer& installer;TextButton install{"INSTALL ALL"},videoOnlyInstall{"VIDEO ONLY"},cancel{"CANCEL"},later{"LATER"},browse{"BROWSE"},useDefault{"DEFAULT"};ComboBox processing;std::unique_ptr<FileChooser> chooser;bool choosing=false,lastRunning=false,lastReady=false;int lastPercent=-1;String lastMessage;
};
// ONLINE SAMPLING: download tools only on explicit request. No shell, browser cookies,
// accounts, playlists or live streams. Persistent media is never removed on editor close.
class OnlineDownload {
public:
 ~OnlineDownload(){cancel=true;if(worker.joinable())worker.join();}
 std::atomic<bool> active{false},cancel{false};std::atomic<int> percent{-1};
 String status(){std::lock_guard<std::mutex> l(mu);return message;}
 File take(){std::lock_guard<std::mutex> l(mu);auto f=ready;ready=File();return f;}
 void start(const String& id,int quality){if(active.exchange(true))return;if(worker.joinable())worker.join();cancel=false;percent=-1;{std::lock_guard<std::mutex> l(mu);ready=File();message="Preparing online engine...";}try{worker=std::thread([this,id,quality]{try{download(id,quality);}catch(const std::exception& e){report(String(e.what()));percent=-1;}catch(...){report("Online import failed");percent=-1;}active=false;});}catch(...){active=false;report("Cannot start download");}}
 void startUpdate(){if(active.exchange(true))return;if(worker.joinable())worker.join();cancel=false;percent=-1;try{worker=std::thread([this]{try{downloadUpdate();}catch(const std::exception& e){report(String(e.what()));percent=-1;}catch(...){report("Update failed");percent=-1;}active=false;});}catch(...){active=false;report("Cannot start update");}}
 File takeInstaller(){std::lock_guard<std::mutex> lock(mu);auto f=installer;installer=File();return f;}
private:
 File installer;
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
 void downloadUpdate(){
#if JUCE_WINDOWS || JUCE_MAC
  const String repo="bryan27441/Palm-Sample-Engine";auto dir=File::getSpecialLocation(File::userDocumentsDirectory).getChildFile("PALM Updates");if(dir.createDirectory().failed())throw std::runtime_error("Cannot create update folder");auto stage=dir.getChildFile("stage-"+Uuid().toString());if(stage.createDirectory().failed())throw std::runtime_error("Cannot create update stage");struct CleanupUpdate{File dir;~CleanupUpdate(){dir.deleteRecursively();}} cleanup{stage};auto log=stage.getChildFile("update.log"),meta=stage.getChildFile("release.json");
#if JUCE_WINDOWS
  auto curl=ba_install::systemTool("curl.exe");const String prefix="PALM-Setup-",suffix="-BETA.exe";
#else
  auto curl=File("/usr/bin/curl");const String prefix="PALM-Sampling-Engine-";
#if defined(__arm64__) || defined(__aarch64__)
  const String suffix="-macOS-arm64.pkg";
#else
  const String suffix="-macOS-x86_64.pkg";
#endif
#endif
  auto get=[&](const String& url,const File& dst,int64 limit,int timeout,const std::function<void()>& update={}){return run({curl.getFullPathName(),"--fail","--location","--silent","--show-error","--connect-timeout","15","--max-time",String(timeout/1000),"--max-filesize",String(limit),"--proto","=https","--proto-redir","=https","--output",dst.getFullPathName(),url},log,timeout+1000,update);};
  report("Checking official PALM release...");if(!get("https://api.github.com/repos/"+repo+"/releases/tags/PALMENGINEV3",meta,4000000,30000))throw std::runtime_error("Update check failed");auto release=JSON::parse(meta.loadFileAsString());if((bool)release.getProperty("draft",var()))throw std::runtime_error("Release not published");auto assets=release.getProperty("assets",var());String name,url,digest;int64 bytes=0;const int installed=JucePlugin_VersionCode;int best=((installed>>16)&255)*10000+((installed>>8)&255)*100+(installed&255);auto* list=assets.getArray();if(!list)throw std::runtime_error("Invalid release data");for(const auto& asset:*list){auto n=asset.getProperty("name",var()).toString();if(!n.startsWith(prefix)||!n.endsWith(suffix))continue;auto v=n.substring(prefix.length(),n.length()-suffix.length());auto parts=StringArray::fromTokens(v,".","");if(parts.size()!=3)continue;bool valid=true;for(auto& part:parts)if(part.isEmpty()||part.length()>2||!part.containsOnly("0123456789"))valid=false;if(!valid)continue;int code=parts[0].getIntValue()*10000+parts[1].getIntValue()*100+parts[2].getIntValue();if(code<=best)continue;auto u=asset.getProperty("browser_download_url",var()).toString();auto h=asset.getProperty("digest",var()).toString();auto size=(int64)asset.getProperty("size",var());if(u!="https://github.com/"+repo+"/releases/download/PALMENGINEV3/"+n||!h.startsWith("sha256:")||h.length()!=71||!h.substring(7).containsOnly("0123456789abcdefABCDEF")||size<1024||size>3000000000LL)continue;best=code;name=n;url=u;digest=h.substring(7);bytes=size;}
  if(name.isEmpty()){report("No newer verified installer for this platform.");percent=-1;return;}auto payload=stage.getChildFile(name);report("Downloading "+name);percent=0;if(!get(url,payload,bytes,900000,[&]{percent.store((int)std::clamp<int64>(payload.getSize()*100/bytes,0,99));})||payload.getSize()!=bytes)throw std::runtime_error("Update download failed");report("Verifying installer SHA-256...");percent=99;
#if JUCE_WINDOWS
  if(!verify(payload,digest,log))throw std::runtime_error("Installer integrity check failed");
#else
  if(!run({"/usr/bin/shasum","-a","256",payload.getFullPathName()},log,120000)||!log.loadFileAsString().substring(0,64).equalsIgnoreCase(digest))throw std::runtime_error("Installer integrity check failed");
#endif
  check();auto dest=dir.getNonexistentChildFile(payload.getFileNameWithoutExtension(),payload.getFileExtension(),false);if(!payload.moveFileTo(dest))throw std::runtime_error("Cannot save installer");{std::lock_guard<std::mutex> lock(mu);installer=dest;message="Update downloaded. Save project, close DAW, then run installer.";}percent=100;
#endif
 }
 void download(const String& id,int quality){
#if JUCE_WINDOWS || JUCE_MAC
  auto base=ba_install::root().getChildFile("Online-033");if(base.createDirectory().failed())throw std::runtime_error("Cannot create online engine folder");InterProcessLock lock("PALM.Online.033");if(!lock.enter(0))throw std::runtime_error("Another PALM instance is importing online audio");struct Unlock{InterProcessLock& l;~Unlock(){l.exit();}} unlock{lock};auto downloadStore=mediaStore();auto stage=downloadStore.getSiblingFile("DownloadScratch").getChildFile("stage-"+Uuid().toString());if(stage.createDirectory().failed())throw std::runtime_error("Cannot create download folder on selected cache disk");struct Cleanup{File dir;~Cleanup(){dir.deleteRecursively();}} cleanup{stage};
  auto target=downloadStore.getChildFile("youtube-"+id);String prefix=quality==3?"fast-original-":quality==2?"fast-720-":"fast-480-";auto compact=target.getChildFile(prefix+"v1.mkv");auto ff=ba_install::videoTool();auto log=stage.getChildFile("download.log");
  auto cachedValid=[&](const File& f){if(!f.existsAsFile()||f.getSize()<=1024)return false;if(!ff.existsAsFile())return true;return run({ff.getFullPathName(),"-nostdin","-v","error","-i",f.getFullPathName(),"-t","0.2","-map","0:a:0","-map","0:v:0","-f","null","-"},log,30000);};
  report("Checking existing sample cache...");Array<File> candidates;candidates.add(compact);if(target.isDirectory())for(const auto& f:target.findChildFiles(File::findFiles,false,prefix+"*.mkv"))if(f!=compact)candidates.add(f);
  for(const auto& root:mediaRoots()){auto previous=root.getChildFile("youtube-"+id);if(previous!=target&&previous.isDirectory())for(const auto& f:previous.findChildFiles(File::findFiles,false,prefix+"*.mkv"))candidates.addIfNotAlreadyThere(f);}
  for(const auto& f:candidates)if(cachedValid(f)){check();std::lock_guard<std::mutex> l(mu);ready=f;message="Cached video reused // no download // "+String(f.getSize()/1000000.0,2)+" MB";percent=100;return;}
  if(!ff.existsAsFile())throw std::runtime_error("Install video engine from ENGINES first, then retry URL");
  // An invalid cached path can still be referenced by an old FLP. Never overwrite it.
  if(compact.exists())compact=target.getChildFile(prefix+Uuid().toString()+".mkv");
  auto failWithLog=[&](const char* reason){auto tail=log.loadFileAsString();base.getChildFile("last-error.txt").replaceWithText(String(reason)+"\n"+tail.substring(std::max(0,tail.length()-12000)));throw std::runtime_error(reason);};
  
#if JUCE_MAC
  auto yt=ba_install::assets().getChildFile("video/yt-dlp");auto js=ba_install::assets().getChildFile("video/deno");if(!yt.existsAsFile()||!js.existsAsFile())throw std::runtime_error("Online tools missing - reinstall PALM package");
#else
  auto yt=tool(base,"yt-dlp/yt-dlp","yt-dlp.exe","yt-dlp.exe",stage);auto js=tool(base,"denoland/deno","deno-x86_64-pc-windows-msvc.zip","deno.exe",stage);
#endif
  report("Downloading video + best available audio...");percent=-1;
  StringArray args={yt.getFullPathName(),"--ignore-config","--no-plugin-dirs","--no-remote-components","--no-playlist","--print-to-file","%(title)s",stage.getChildFile("title.txt").getFullPathName(),"--print-to-file","%(duration)s",stage.getChildFile("duration.txt").getFullPathName(),"--no-simulate","--no-wait-for-video","--no-live-from-start","--no-js-runtimes","--js-runtimes","deno:"+js.getFullPathName(),"--ffmpeg-location",ba_install::videoTool().getFullPathName(),"--newline","--progress","--progress-template","download:PALM_PROGRESS:%(progress._percent_str)s|%(progress._speed_str)s","--match-filter","duration <= 300 & !is_live","--max-filesize","250M","--socket-timeout","15","--retries","2","--concurrent-fragments","4","--format",(quality==3?String("bv+ba/b"):quality==2?String("bv[height<=720]+ba/b[height<=720]"):String("bv[height<=480]+ba/b[height<=480]")),"--merge-output-format","mkv","--output",stage.getChildFile("sample.%(ext)s").getFullPathName(),"--","https://www.youtube.com/watch?v="+id};
  bool ok=run(args,log,600000,[&]{if(log.getSize()>2000000)return;auto lines=StringArray::fromLines(log.loadFileAsString());for(int i=lines.size()-1;i>=0;--i){if(lines[i].startsWith("PALM_PROGRESS:")){auto v=lines[i].fromFirstOccurrenceOf(":",false,false).trim();auto amount=v.upToFirstOccurrenceOf("|",false,false).trim();auto speed=v.fromFirstOccurrenceOf("|",false,false).trim();if(amount.endsWithChar('%'))percent.store(jlimit(0,99,(int)amount.getDoubleValue()));if(speed.isNotEmpty()&&speed!="NA"&&speed!="None")report("Downloading video / audio // "+speed);break;}}});
  if(!ok){auto tail=log.loadFileAsString();base.getChildFile("last-error.txt").replaceWithText(tail.substring(std::max(0,tail.length()-12000)));throw std::runtime_error("Download failed - see LOG; try another authorized URL");}
  File result;for(const auto& ext:{"mp4","webm","mkv"}){auto f=stage.getChildFile("sample."+String(ext));if(f.getSize()>1024)result=f;}if(result==File())throw std::runtime_error("No compatible video received (max 5 minutes; no livestreams)");check();
  double duration=stage.getChildFile("duration.txt").loadFileAsString().trim().getDoubleValue();if(!std::isfinite(duration)||duration<=0||duration>300)throw std::runtime_error("Cannot determine valid clip duration");
  // Container remux only: preserve original audio and video packets, no re-encoding.
  auto encoded=stage.getChildFile("ready.mkv");report("Finalizing media (no re-encoding)...");percent=99;
  if(!run({ff.getFullPathName(),"-nostdin","-hide_banner","-loglevel","error","-y","-i",result.getFullPathName(),"-map","0:v:0","-map","0:a:0","-c","copy",encoded.getFullPathName()},log,120000))failWithLog("Media remux failed - see LOG");
  if(encoded.getSize()<1024||encoded.getSize()>300000000)failWithLog("Media size limit exceeded or invalid");result=encoded;check();
  if(!run({ff.getFullPathName(),"-nostdin","-v","error","-i",result.getFullPathName(),"-t","0.2","-map","0:a:0","-map","0:v:0","-f","null","-"},log,30000))throw std::runtime_error("Downloaded media has invalid audio or video");check();if(target.createDirectory().failed())throw std::runtime_error("Cannot save sample cache");auto f=compact;if(f.existsAsFile())throw std::runtime_error("Compact cache already exists but is invalid");if(!result.moveFileTo(f))throw std::runtime_error("Cannot publish downloaded sample");if(stage.getChildFile("title.txt").existsAsFile())stage.getChildFile("title.txt").copyFileTo(target.getChildFile("title.txt"));{std::lock_guard<std::mutex> l(mu);ready=f;message="Sample ready // "+String(f.getSize()/1000000.0,2)+" MB";}percent=100;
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
 OnlinePage(){auto add=[this](Component& c){addAndMakeVisible(c);};for(auto* b:{&download,&back,&cancel,&log,&search,&applyBpm,&openResult,&webSearch})add(*b);add(updateButton);updateButton.onClick=[this]{notice.clear();updateJob.startUpdate();};add(url);add(query);add(reference);add(allowed);add(results);add(qualityChoice);qualityChoice.addItem("FAST / 480p",1);qualityChoice.addItem("BALANCED / 720p",2);qualityChoice.addItem("ORIGINAL",3);qualityChoice.setSelectedId(1,dontSendNotification);results.setTextWhenNothingSelected("Catalogue matches (select one)");results.onChange=[this]{int i=results.getSelectedId()-1;if(i>=0&&i<(int)matches.size())reference.setText(String(matches[(size_t)i].bpm,2),false);updateApply();};url.setTextToShowWhenEmpty("https://www.youtube.com/watch?v=...",Colours::grey);query.setTextToShowWhenEmpty("Artist - track",Colours::grey);reference.setTextToShowWhenEmpty("Reference BPM",Colours::grey);reference.setInputRestrictions(7,"0123456789.");reference.onTextChange=[this]{updateApply();};allowed.setButtonText("I have permission to download / sample this media");download.onClick=[this]{if(!allowed.getToggleState()){notice="Confirm permission first.";repaint();return;}auto id=ba::youtubeVideoId(url.getText().trim().toStdString());if(id.empty()){notice="Paste a single valid YouTube video URL.";repaint();return;}notice.clear();pending=File();job.start(String(id),qualityChoice.getSelectedId());};cancel.onClick=[this]{if(isUpdate)updateJob.cancel=true;else job.cancel=true;};back.onClick=[this]{setVisible(false);};log.onClick=[] {auto f=ba_install::root().getChildFile("Online-033/last-error.txt");if(f.existsAsFile())f.startAsProcess();};search.onClick=[this]{if(lookup.active.load())return;searchRequested=true;updateApply();auto q=cleanBpmTitle(query.getText());if(q.isEmpty()){notice="Enter a real track title to search, or type a reference BPM manually.";repaint();return;}notice="Searching Deezer / open BPM catalogues...";results.clear(dontSendNotification);matches.clear();reference.clear();discardLookup=false;lookup.start(q.substring(0,250));updateApply();search.setEnabled(false);repaint();};webSearch.onClick=[this]{searchRequested=true;updateApply();auto q=cleanBpmTitle(query.getText());if(q.isEmpty()){notice="Enter an artist / track first";repaint();return;}URL("https://www.google.com/search").withParameter("q",q+" BPM").launchInDefaultBrowser();notice="Enter the BPM found in the browser, then APPLY BPM.";repaint();};applyBpm.onClick=[this]{if(sourceIdentity==File()||!onReference){notice="No current sample / reopen BPM ONLINE";repaint();return;}double b=reference.getText().getDoubleValue();if(!validReference()){notice="Choose a catalogue result or enter a BPM (40-240).";repaint();return;}if(onReference(b,sourceIdentity))setVisible(false);else{notice="Sample changed or busy / retry or reopen BPM ONLINE";repaint();}};openResult.onClick=[this]{consume();};startTimerHz(5);}
 ~OnlinePage()override{stopTimer();}
 void showFor(const String& title,const File& identity,bool bpmMode,double sourceBpm=0){sourceIdentity=identity;isUpdate=false;isBpm=bpmMode;searchRequested=false;discardLookup=lookup.active.load();String ignored;lookup.take(ignored);matches.clear();results.clear(dontSendNotification);reference.clear();query.setText(title,false);notice=bpmMode?(title.isEmpty()?"No reliable title: enter artist / track manually.":"Current sample: "+String(sourceBpm,2)+" BPM / click SEARCH BPM."):String();for(auto* b:{&download,&cancel,&log,&openResult})b->setVisible(!isBpm);url.setVisible(!isBpm);allowed.setVisible(!isBpm);qualityChoice.setVisible(!isBpm);updateButton.setVisible(false);for(auto* b:{&search,&webSearch})b->setVisible(isBpm);updateApply();query.setVisible(isBpm);reference.setVisible(isBpm);results.setVisible(isBpm);setVisible(true);toFront(false);resized();repaint();}
 void showUpdate(){isUpdate=true;isBpm=false;searchRequested=false;notice=updateJob.active.load()?String():String("Check the official PALM release for a newer installer.");for(auto* b:{&download,&log,&openResult,&search,&webSearch,&applyBpm})b->setVisible(false);url.setVisible(false);allowed.setVisible(false);qualityChoice.setVisible(false);query.setVisible(false);reference.setVisible(false);results.setVisible(false);updateButton.setVisible(true);cancel.setVisible(true);setVisible(true);toFront(false);resized();repaint();}
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));g.setColour(Colour(0xff777777));g.drawRect(getLocalBounds());auto r=getLocalBounds().reduced(18);g.setFont(TerminalLook::mono(19.f));g.setColour(Colour(0xff55ed48));g.drawFittedText(isUpdate?"~/ PALM // ENGINE UPDATE":isBpm?"~/ PALM // BPM ONLINE":"~/ PALM // VIDEO DOWNLOADER",r.removeFromTop(30),Justification::centredLeft,1);g.setFont(TerminalLook::mono(12.f));g.setColour(Colours::white);g.drawFittedText(isUpdate?"OFFICIAL RELEASE | platform-specific | SHA-256 verified":isBpm?"CURRENT SAMPLE | catalogue + manual apply":"FAST IMPORT | original audio | max 5 min",r.removeFromTop(23),Justification::centredLeft,1);r.removeFromTop(isUpdate?48:isBpm?130:119);auto status=r.removeFromTop(44);g.setColour(Colour(0xff55ed48));auto& displayedJob=isUpdate?updateJob:job;auto p=displayedJob.percent.load();g.drawFittedText((!isBpm&&p>=0?String(p)+"% | ":String())+(notice.isNotEmpty()?notice:(!isBpm?displayedJob.status():String())),status,Justification::centredLeft,3);if(!isBpm){auto bar=r.removeFromTop(6);g.setColour(Colour(0xff333333));g.fillRect(bar);if(p>=0){bar.setWidth(bar.getWidth()*p/100);g.setColour(Colour(0xff55ed48));g.fillRect(bar);}}}
 void resized()override{auto r=getLocalBounds().reduced(18);r.removeFromTop(53);if(isUpdate){auto row=r.removeFromTop(36);updateButton.setBounds(row.removeFromLeft(row.getWidth()*2/3).reduced(2));cancel.setBounds(row.reduced(2));}else if(isBpm){auto row=r.removeFromTop(32);search.setBounds(row.removeFromRight(125).reduced(2));query.setBounds(row.reduced(2));results.setBounds(r.removeFromTop(32).reduced(2));row=r.removeFromTop(32);applyBpm.setBounds(row.removeFromRight(160).reduced(2));reference.setBounds(row.reduced(2));webSearch.setBounds(r.removeFromTop(32).reduced(2));}else{qualityChoice.setBounds(r.removeFromTop(28).reduced(2));url.setBounds(r.removeFromTop(28));allowed.setBounds(r.removeFromTop(27));auto buttons=r.removeFromTop(34);for(auto* b:{&download,&cancel,&log,&openResult})b->setBounds(buttons.removeFromLeft(buttons.getWidth()/(b==&download?4:b==&cancel?3:b==&log?2:1)).reduced(2));}auto bottom=r.removeFromBottom(30);back.setBounds(bottom.reduced(2));}
private:
 OnlineDownload job,updateJob;OnlineBpmLookup lookup;std::vector<OnlineBpmLookup::Match> matches;File pending,sourceIdentity;bool discardLookup=false,isBpm=false,isUpdate=false,searchRequested=false;String notice;TextEditor url,query,reference;ComboBox results,qualityChoice;ToggleButton allowed;TextButton updateButton{"DOWNLOAD UPDATE"},download{"IMPORT URL"},back{"BACK TO SAMPLER"},cancel{"CANCEL"},log{"LOG"},search{"SEARCH BPM"},applyBpm{"APPLY BPM"},openResult{"LOAD SAMPLE"},webSearch{"WEB SEARCH (FALLBACK)"};
 bool validReference()const{auto t=reference.getText().trim();int dots=0;for(int i=0;i<t.length();++i)if(t[i]=='.')++dots;double b=t.getDoubleValue();return t.isNotEmpty()&&t.containsOnly("0123456789.")&&dots<=1&&std::isfinite(b)&&b>=40&&b<=240;}
 void updateApply(){applyBpm.setVisible(isBpm&&searchRequested);applyBpm.setEnabled(isBpm&&searchRequested&&!lookup.active.load()&&validReference()&&sourceIdentity!=File());}
 void consume(){if(pending.existsAsFile()&&onReady&&onReady(pending)){pending=File();setVisible(false);}}
 void timerCallback()override{auto installer=updateJob.takeInstaller();if(installer.existsAsFile())installer.revealToUser();auto f=job.take();if(f.existsAsFile()){pending=f;if(isShowing()&&!isBpm&&!isUpdate)consume();}if(!isShowing())return;if(!lookup.active.load()){String error;auto found=lookup.take(error);if(discardLookup){discardLookup=false;}else if(isBpm&&!found.empty()){matches=std::move(found);results.clear(dontSendNotification);int id=1;for(const auto& v:matches)results.addItem(v.title+" / "+String(v.bpm,2)+" BPM",id++);results.setSelectedId(1,dontSendNotification);reference.setText(String(matches.front().bpm,2),false);notice="Reference found. Check title/version and source, then APPLY BPM.";}else if(isBpm&&error.isNotEmpty())notice=error;}updateApply();search.setEnabled(!lookup.active.load());download.setEnabled(!job.active.load());qualityChoice.setEnabled(!job.active.load());updateButton.setEnabled(!updateJob.active.load());cancel.setEnabled(isUpdate?updateJob.active.load():job.active.load());openResult.setEnabled(pending.existsAsFile());repaint();}
};

class Editor final:public AudioProcessorEditor,public FileDragAndDropTarget,private Timer {
 struct HostFocusListener final : MouseListener {
  Editor& owner;bool dragStarted=false;
  void mouseDown(const MouseEvent& e) override {dragStarted=false;int index=owner.padIndexFor(e.originalComponent);if(index>=0&&e.mods.isPopupMenu()){owner.selected=index;owner.showMergeMenu(owner.cursorTime,index);}}
  void mouseDrag(const MouseEvent& e) override {if(dragStarted||!e.mods.isAltDown()||!e.mouseWasDraggedSinceMouseDown())return;int index=owner.padIndexFor(e.originalComponent);if(index<0)return;auto f=owner.proc.preparedDrag(index);if(f.existsAsFile()){dragStarted=true;StringArray files;files.add(f.getFullPathName());DragAndDropContainer::performExternalDragDropOfFiles(files,false,&owner);}}
  explicit HostFocusListener(Editor& e):owner(e){}
  void mouseUp(const MouseEvent& e) override {
   for(auto* c=e.originalComponent;c && c!=&owner;c=c->getParentComponent())
    if(dynamic_cast<TextEditor*>(c)!=nullptr) return;
   Component::SafePointer<Editor> safe(&owner);
   MessageManager::callAsync([safe]{if(auto* ed=safe.getComponent()) ed->releaseGridKeyboardFocus();});
  }
 } hostFocusListener{*this};
public:
 explicit Editor(Processor& p):AudioProcessorEditor(&p),proc(p),firstLaunch(p.engines){setLookAndFeel(&terminal);setWantsKeyboardFocus(false);setMouseClickGrabsKeyboardFocus(false);
  auto button=[&](TextButton& b,String t,std::function<void()> fn){b.setButtonText(t);b.setWantsKeyboardFocus(false);b.setMouseClickGrabsKeyboardFocus(false);b.onClick=std::move(fn);addAndMakeVisible(b);};
  button(sourcePlay,"PLAY SAMPLE",[this]{proc.toggleSource();sourcePlay.setButtonText(proc.sourcePlaying.load()?"PAUSE":"PLAY SAMPLE");});button(sourceRestart,"RESTART",[this]{proc.restartSource();sourcePlay.setButtonText(proc.sourcePlaying.load()?"PAUSE":"PLAY SAMPLE");setFollow(false);viewStart=0;invalidateWave();});sourcePlay.setColour(TextButton::buttonColourId,Colour(0xff255b25));sourcePlay.setTooltip("Play or pause original sample. Space belongs to FL Studio; incoming MIDI notes take priority.");sourceRestart.setTooltip("Rewind original sample and pause. Press Play Sample to start from zero.");for(auto* b:{&sourcePlay,&sourceRestart}){b->setWantsKeyboardFocus(false);b->setMouseClickGrabsKeyboardFocus(false);b->setEnabled(false);}
  button(open,"OPEN",[this]{chooseMedia();});button(recentButton,"RECENT SAMPLES",[this]{showRecent();});recentButton.setTooltip("Open previously used samples");button(onlineButton,"VIDEO DOWNLOADER",[this]{onlinePage.showFor({},File(),false);});button(bpmOnline,"BPM ANALYSE",[this]{if(tapMode&&!ModifierKeys::getCurrentModifiersRealtime().isShiftDown())tapBeat();else showRhythm();});bpmOnline.setTooltip("Choose audio analysis, TAP BPM or online search. During TAP, Shift-click to finish or switch mode.");bpmOnline.setEnabled(false);onlineButton.setTooltip("Import authorised audio/video from YouTube");onlinePage.onReady=[this](const File& f){if(proc.isImportBusy()||proc.engines.running())return false;openMedia(f);return true;};onlinePage.onReference=[this](double value,const File& identity){return proc.applyReference(value,identity);};open.setTooltip("Open a file or drag audio/video directly onto this plugin. Shift-click: recent samples.");
  button(find,"FIND SAMPLES",[this]{int chosen=mode.getSelectedId();if(snap.busy||chosen<1||chosen>8)return;if(chosen>=5&&chosen<=8){proc.findLoopCandidates(16,1<<(chosen-5),page);return;}auto m=static_cast<ba::Mode>(chosen-1);proc.generate(m,count.getText().getIntValue(),step.getText().getDoubleValue(),variation.getValue()/100.);});
  button(undo,"UNDO",[this]{proc.edit([](auto&s){s.undo();});});button(redo,"REDO",[this]{proc.edit([](auto&s){s.redo();});});button(half,"/2",[this]{proc.edit([](auto&s){s.setTempo(s.state().bpm/2);});});button(doubleB,"x2",[this]{proc.edit([](auto&s){s.setTempo(s.state().bpm*2);});});button(sync,"SYNC",[this]{proc.edit([](auto&s){s.setSync(!s.state().sync);});});for(auto name:{"CONTINUOUS","GATE","ONE SHOT","SLICE GATE"})playMode.addItem(name,playMode.getNumItems()+1);playMode.setSelectedId(1,dontSendNotification);playMode.onChange=[this]{auto m=static_cast<ba::Playback>(playMode.getSelectedId()-1);proc.edit([m](auto&s){s.setPlayback(m);});};addAndMakeVisible(playMode);
  if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone){auto bpmFile=ba_install::root().getChildFile("standalone-bpm.txt");double savedBpm=bpmFile.existsAsFile()?bpmFile.loadFileAsString().getDoubleValue():0.;if(savedBpm>=20.&&savedBpm<=300.)proc.hostBpm.store(savedBpm);hostBpmBox.setFont(TerminalLook::mono(14.f));hostBpmBox.setInputRestrictions(6,"0123456789.");hostBpmBox.setJustification(Justification::centred);hostBpmBox.setTooltip("Standalone project tempo used by SYNC.");hostBpmBox.setText(String(proc.hostBpm.load(),1),false);auto commitBpm=[this]{double v=hostBpmBox.getText().getDoubleValue();if(v<20.||v>300.)v=proc.hostBpm.load();proc.hostBpm.store(v);hostBpmBox.setText(String(v,1),false);auto f=ba_install::root().getChildFile("standalone-bpm.txt");f.getParentDirectory().createDirectory();f.replaceWithText(String(v,2));};hostBpmBox.onReturnKey=[this,commitBpm]{commitBpm();hostBpmBox.giveAwayKeyboardFocus();};hostBpmBox.onFocusLost=commitBpm;addAndMakeVisible(hostBpmBox);pianoRollButton.setButtonText("PIANO ROLL");pianoRollButton.onClick=[this]{rollWin(true);};addAndMakeVisible(pianoRollButton);exportButton.setButtonText("EXPORT");exportButton.setTooltip("Save every chop, or the whole piano roll loop, as WAV and/or MP3");exportButton.onClick=[this]{PopupMenu m;m.addItem(1,"Export all chops as WAV");m.addItem(2,"Export all chops as MP3");m.addItem(3,"Export all chops as WAV + MP3");m.addSeparator();m.addItem(4,"Export piano roll loop as WAV");m.addItem(5,"Export piano roll loop as MP3");m.addItem(6,"Export piano roll loop as WAV + MP3");m.showMenuAsync(PopupMenu::Options().withTargetComponent(&exportButton),[this](int id){if(id<1)return;if(id>=4){auto& w=rollWin(false);proc.exportLoopAsync(id-3,w.notesCopy(),w.barsCount());return;}AudioBuffer<float> a;double rate=44100;std::vector<ba::Chop> chops;String name;if(!proc.exportData(a,rate,chops,name)||chops.empty()){AlertWindow::showMessageBoxAsync(MessageBoxIconType::WarningIcon,"PALM - Export chops","Load a sample and create chops first.");return;}chooser=std::make_unique<FileChooser>("Choose the export folder",File::getSpecialLocation(File::userMusicDirectory));chooser->launchAsync(FileBrowserComponent::openMode|FileBrowserComponent::canSelectDirectories,[a=std::move(a),rate,chops=std::move(chops),name,id](const FileChooser& fc){auto dir=fc.getResult();if(dir==File())return;exportChopsAsync(a,rate,chops,dir,name,id==1||id==3,id==2||id==3);});});};addAndMakeVisible(exportButton);}
  button(mono,"MONO",[this]{proc.edit([](auto&s){s.setMono(!s.state().mono);});});button(snapButton,"SNAP",[this]{proc.edit([](auto&s){s.setSnap(!s.state().snap);});});button(zoomOut,"- ZOOM",[this]{changeZoom(.5);});button(zoomIn,"+ ZOOM",[this]{changeZoom(2);});snapButton.setTooltip("Drag pads freely by default. Shift-drag snaps when SNAP is ON; Alt overrides snap. Ctrl-drag start trims; drag selected end to trim. Ctrl+Shift-click sets first beat.");button(audition,"AUDITION",[this]{if(selected>=0&&selected<(int)snap.state.chops.size())proc.preview=selected;});audition.setTooltip("Play the selected slice. Shift-click a pad to select silently; moving a grid marker never plays audio.");button(stemImport,"AI STEMS",[this]{if(snap.stemBusy)proc.cancelStems();else if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())chooseStems();else if(proc.engines.running())proc.engines.cancel();else showStemMenu();});stemImport.setTooltip("Choose STEM mode or separate the current sample. Shift-click to import existing WAV stems.");
  button(engineMenu,"ENGINES",[this]{showEngines();});engineMenu.setTooltip("Install or repair the optional AI and video engines; select CPU/GPU mode.");const char* stemNames[]={"VOCALS","MELODY","BASS","DRUMS"};for(int i=0;i<4;++i){button(stemButtons[i],stemNames[i],[this,i]{proc.toggleStem(i,ModifierKeys::getCurrentModifiersRealtime().isShiftDown());});auto& f=stemFaders[i];f.setSliderStyle(Slider::LinearBar);f.setRange(0,150,1);f.setValue(100,dontSendNotification);f.setTextValueSuffix(" %");f.setDoubleClickReturnValue(true,100);f.setName(String(stemNames[i])+" volume");f.setTooltip(String(stemNames[i])+" volume: 0-150%; double-click resets to 100%. Boost can clip.");f.setColour(Slider::trackColourId,Colour(0xff255b25));f.onValueChange=[this,i]{proc.setStemLevel(i,(float)(stemFaders[i].getValue()/100.));};f.setEnabled(false);addAndMakeVisible(f);}
  for(auto t:{"Find","Slicer","Random","Transient","Loop 1 bar","Loop 2 bars","Loop 4 bars","Loop 8 bars"})mode.addItem(t,mode.getNumItems()+1);mode.setSelectedId(1);mode.onChange=[this]{find.setButtonText(mode.getSelectedId()>=5?"FIND LOOPS":"FIND SAMPLES");};addAndMakeVisible(mode);
  for(auto t:{"16","32","64","128","256","512","1024"})count.addItem(t,count.getNumItems()+1);count.setSelectedId(2);addAndMakeVisible(count);
  for(auto t:{"0.0625","0.125","0.25","0.5","1","2","4","8","16"})step.addItem(t,step.getNumItems()+1);step.setSelectedId(5);step.setTooltip("Beat subdivision: 1 = one beat. All automatic cuts stay on this grid.");step.onChange=[this]{invalidateWave();};addAndMakeVisible(step);
  for(int i=0;i<8;++i)bank.addItem("Bank "+String(i+1),i+1);bank.setSelectedId(1,dontSendNotification);bank.onChange=[this]{int b=bank.getSelectedId()-1;page=0;selected=b*128;pages.setSelectedId(1,dontSendNotification);proc.edit([b](auto&s){s.setBank(b);});};addAndMakeVisible(bank);
  for(int i=0;i<8;++i)pages.addItem("Pads "+String(i*16+1)+"-"+String(i*16+16),i+1);pages.setSelectedId(1);pages.onChange=[this]{page=pages.getSelectedId()-1;selected=snap.state.bank*128+page*16;updatePads();};addAndMakeVisible(pages);
  bpm.setFont(TerminalLook::mono(14.f));bpm.setTextToShowWhenEmpty("--",Colour(0xffeac16c));bpm.setInputRestrictions(7,"0123456789.");bpm.onReturnKey=[this]{double v=bpm.getText().getDoubleValue();proc.edit([v](auto&s){s.setTempo(v);});bpm.giveAwayKeyboardFocus();};addAndMakeVisible(bpm);variation.setRange(0,100,1);variation.setValue(65);variation.setSliderStyle(Slider::LinearHorizontal);variation.setTextBoxStyle(Slider::TextBoxRight,false,36,20);variation.setTooltip("Auto Cut variation / diversity (0-100)");addAndMakeVisible(variation);
  for(int i=0;i<16;++i){pads[i]=std::make_unique<TextButton>();pads[i]->getProperties().set("palmPad",true);button(*pads[i],String(i+1),[this,i]{selected=snap.state.bank*128+page*16+i;auto mods=ModifierKeys::getCurrentModifiersRealtime();if(!mods.isShiftDown()&&!mods.isAltDown()&&!mods.isPopupMenu())proc.preview=selected;updatePads();});pads[i]->setTriggeredOnMouseDown(true);pads[i]->setTooltip("Click: play. Shift-click: select. Right-click: edit. Alt-drag: prepared WAV.");}
  button(videoFull,"FULL VIDEO",[this]{setVideoOnly(!videoOnly);});button(videoDetach,"DETACH",[this]{toggleDetached();});videoDetach.setTooltip("Open a separate video window for OBS / TikTok. Right-click the video for clean capture, aspect ratio, always-on-top and fullscreen.");videoDetach.setEnabled(false);button(videoQuality,"HQ NEXT",[this]{originalQuality=!originalQuality;videoQuality.setButtonText(originalQuality?"HQ NEXT":"LIGHT NEXT");});videoQuality.setTooltip("Next import: original-size high-quality JPEG or lighter 960px preview");
  button(gridAuto,"GRID AUTO",[this]{if(ModifierKeys::getCurrentModifiersRealtime().isShiftDown())proc.reanalyseTempo();else proc.edit([](auto&s){s.resetGrid();});});gridAuto.setTooltip("Restore detected grid. Shift-click: reanalyse BPM with the new detector, keeping chop positions (resets edit history). Find Samples regenerates cues.");
  button(pitchReset,"RESET",[this]{if(pitch.isEnabled())pitch.setValue(0,sendNotificationSync);});
  pitch.setRange(-24,24,1);pitch.setSliderStyle(Slider::LinearHorizontal);pitch.setTextBoxStyle(Slider::TextBoxRight,false,65,24);pitch.setTextValueSuffix(" st");pitch.setName("Pitch in semitones");pitch.setTooltip("Manual pitch independent of BPM; applies to next triggered note");pitch.setDoubleClickReturnValue(true,0);pitch.onValueChange=[this]{proc.editPitch(selected,pitch.getValue(),true);snap.state.globalPitch=pitch.getValue();};addAndMakeVisible(pitch);
  button(follow,"FOLLOW ON",[this]{setFollow(!followEnabled);});follow.setTooltip("Continuously scroll grid and waveform with playback. Shift-wheel pans and pauses follow; click FOLLOW to resume.");setFollow(true);
  find.setColour(TextButton::buttonColourId,Colour(0xff151515));open.setColour(TextButton::buttonColourId,Colour(0xff151515));
  addChildComponent(onlinePage);addChildComponent(firstLaunch);setResizable(true,true);setResizeLimits(680,480,1320,900);auto dims=proc.rememberedEditorSize();setSize(dims[0],dims[1]);rememberSize=true;if(!ba_install::setupSeen().existsAsFile()||proc.engines.running())firstLaunch.show();// All mouse-only surfaces, including painted labels and nested controls.
  for(auto* c:{&mode,&count,&step,&bank,&pages,&playMode}){c->setWantsKeyboardFocus(false);c->setMouseClickGrabsKeyboardFocus(false);}
  for(auto* c:{&variation,&pitch}){c->setWantsKeyboardFocus(false);c->setMouseClickGrabsKeyboardFocus(false);}
  for(auto& c:stemFaders){c.setWantsKeyboardFocus(false);c.setMouseClickGrabsKeyboardFocus(false);}
  configureMouseOnly(*this);
  if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone){setWantsKeyboardFocus(true);setMouseClickGrabsKeyboardFocus(true);}
  addMouseListener(&hostFocusListener,true);
  startTimerHz(48);
 }
 ~Editor() override {if(auto* old=listenedTop.getComponent())old->removeKeyListener(&spaceListener);removeMouseListener(&hostFocusListener);stopTimer();chooser.reset();setLookAndFeel(nullptr);}
 bool isInterestedInFileDrag(const StringArray& files) override {return !proc.isImportBusy()&&files.size()==1&&isMediaFile(File(files[0]));}
 void fileDragEnter(const StringArray& files,int,int) override {dropHover=isInterestedInFileDrag(files);repaint();}
 void fileDragExit(const StringArray&) override {dropHover=false;repaint();}
 void filesDropped(const StringArray& files,int,int) override {dropHover=false;if(isInterestedInFileDrag(files))openMedia(File(files[0]));repaint();}
 void paintOverChildren(Graphics& g) override {if(dropHover){g.setColour(Colour(0xc0182926));g.fillRect(getLocalBounds());g.setColour(Colour(0xff55ed48));g.drawRoundedRectangle(getLocalBounds().reduced(5).toFloat(),6.f,2.f);g.setFont(FontOptions(20.f,Font::bold));g.drawText("DROP AUDIO / VIDEO",getLocalBounds(),Justification::centred);}}
 void drawVideoLoading(Graphics& g,juce::Rectangle<int> area){
  auto panel=area.reduced(6).removeFromBottom(std::min(42,std::max(0,area.getHeight()-12)));if(panel.isEmpty())return;
  g.setColour(Colour(0xe6080808));g.fillRoundedRectangle(panel.toFloat(),4.f);
  auto bounds=panel.reduced(8,5);auto bar=bounds.removeFromBottom(4);bounds.removeFromBottom(3);
  g.setFont(TerminalLook::mono(11.f));g.setColour(Colours::white);g.drawFittedText("BUILDING VIDEO CACHE  "+String(shownVideoProgress)+"%",bounds,Justification::centred,1);
  g.setColour(Colour(0xff333333));g.fillRect(bar);bar.setWidth(bar.getWidth()*shownVideoProgress/100);g.setColour(Colour(0xff55ed48));g.fillRect(bar);
 }
 void paint(Graphics& g)override{g.fillAll(Colour(0xff090909));if(videoOnly){if(frame.isValid())g.drawImageWithin(frame,0,0,getWidth(),getHeight(),RectanglePlacement::centred);if(shownVideoProgress>=0&&shownVideoProgress<100)drawVideoLoading(g,getLocalBounds());return;}g.setColour(Colours::white);auto head=area(ba::ui::Title);auto palm=head.removeFromLeft(29);palmMark(g,palm.toFloat().reduced(2),Colours::white);head.removeFromLeft(5);auto titleFont=TerminalLook::mono(getWidth()<850?16.f:23.f);const String fullTitle="~/> PALM SAMPLING ENGINE";const String visibleTitle=String("~/> ")+String("PALM SAMPLING ENGINE").substring(0,titleFrame.characters);const float available=(float)std::max(1,head.getWidth()-9);const float fullWidth=titleFont.getStringWidthFloat(fullTitle);if(fullWidth>available)titleFont=titleFont.withHeight(titleFont.getHeight()*available/fullWidth);g.setFont(titleFont);g.drawText(visibleTitle,head,Justification::centredLeft,false);if(titleFrame.cursor){g.setColour(Colour(0xff55ed48));const int caretX=std::min(head.getRight()-5,head.getX()+(int)std::ceil(titleFont.getStringWidthFloat(visibleTitle))+3);g.fillRect(caretX,head.getCentreY()-7,5,14);}g.setColour(Colour(0xffbcbcbc));g.setFont(TerminalLook::mono(11.f));if(getHeight()>=550){g.drawText(String("v")+JucePlugin_VersionString+" BETA  //  TERMINAL MONO",getWidth()-230,head.getY(),215,head.getHeight(),Justification::centredRight);g.setColour(Colour(0xff777777));g.drawHorizontalLine(head.getBottom()+3,12.f,(float)getWidth()-12);}g.setColour(Colours::white);g.setFont(TerminalLook::mono(12.f));g.drawFittedText(snap.filename,area(ba::ui::FileName),Justification::centredLeft,1);
  if(g.clipRegionIntersects(videoRect)){g.setColour(Colour(0xff080808));g.fillRoundedRectangle(videoRect.toFloat(),6);if(detachedVisible()&&snap.video){g.setColour(Colour(0xff55ed48));g.drawFittedText("VIDEO DETACHED",videoRect.reduced(6),Justification::centred,1);}else if(frame.isValid()&&snap.video)g.drawImageWithin(frame,videoRect.getX(),videoRect.getY(),videoRect.getWidth(),videoRect.getHeight(),RectanglePlacement::centred);else{g.setColour(Colour(0xff909090));g.drawText(snap.video?"VIDEO PREVIEW":snap.busy?"Import / analysis...":snap.duration>0?"AUDIO SAMPLE":"DROP AUDIO / VIDEO HERE",videoRect,Justification::centred);}if(shownVideoProgress>=0&&shownVideoProgress<100)drawVideoLoading(g,videoRect);}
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
  g.setColour(Colour(snap.bpmProcessing?0xffeac16c:0xffc4c4c4));g.drawFittedText(snap.bpmProcessing?"PROCESSING BPM":"SOURCE BPM",area(ba::ui::TempoLabel),Justification::centredLeft,1);g.setColour(Colour(0xffc4c4c4));g.drawText("PITCH",area(ba::ui::PitchScope),Justification::centredLeft);
  if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone){auto hr=area(ba::ui::HostLabel);hr.removeFromRight(68);g.drawFittedText("PROJECT BPM",hr,Justification::centredRight,1);}else g.drawFittedText("HOST "+String(proc.hostBpm.load(),1)+" BPM",area(ba::ui::HostLabel),Justification::centredRight,1);
  g.drawText("MODE / COUNT / STEP",area(ba::ui::CutsLabel),Justification::centredLeft);
  String tempoLabel=String(snap.state.adaptive?"LIVE GRID":"FIXED GRID")+" | BPM "+String(snap.state.bpm,2);if(snap.state.adaptive&&snap.beats.size()>1){double t=cursorTime>=0?cursorTime:snap.beats.front();auto it=std::upper_bound(snap.beats.begin(),snap.beats.end(),t);size_t k=it==snap.beats.begin()?0:std::min(snap.beats.size()-2,size_t(it-snap.beats.begin()-1));tempoLabel+=" | LOCAL "+String(60./(snap.beats[k+1]-snap.beats[k]),1);}if(snap.duration>0&&snap.confidence<=0)tempoLabel+=" | BPM NOT DETECTED";else if(snap.duration>0&&snap.confidence<.25)tempoLabel+=" | AUTO UNCERTAIN";tempoLabel+=" | confidence "+String(snap.confidence*100,0)+"%";if(snap.bpmProcessing)tempoLabel="PROCESSING BPM / please wait";g.drawFittedText(tempoLabel,waveLabelText(),Justification::centredLeft,1);
  g.drawText("SAMPLE PADS",area(ba::ui::BankLabel),Justification::centredLeft);
  auto footer=area(ba::ui::Status);footer.removeFromRight(414);g.drawFittedText("> "+(engineMessage.isNotEmpty()?engineMessage:snap.status),footer,Justification::centredLeft,1);if(shownEngineProgress>=0){auto bar=footer.removeFromBottom(3);g.setColour(Colour(0xff30383a));g.fillRect(bar);g.setColour(Colour(0xff55ed48));bar.setWidth(bar.getWidth()*jlimit(0,100,shownEngineProgress)/100);g.fillRect(bar);}
 }
 void paintWaveBase(Graphics& g,juce::Rectangle<int> bounds,double left,double span){
  g.setColour(Colour(0xff090909));g.fillRect(bounds);if(snap.duration>0){
  Graphics::ScopedSaveState clip(g);g.reduceClipRegion(bounds);auto timeX=[&](double t){return (float)(bounds.getX()+bounds.getWidth()*(t-left)/span);};
  // Grid labels are relative to the chosen first beat, not inferred downbeats.
  double beat=60/snap.state.bpm;double grid=std::clamp(step.getText().getDoubleValue(),.0625,1.);double spacing=bounds.getWidth()*grid*beat/span;int skip=1;while(spacing*skip<9&&skip<1024)skip*=2;double visibleGrid=grid*skip;long long first=(long long)std::ceil(ba::beatIndex(left,snap.state,snap.beats)/visibleGrid);for(long long k=first;k<first+3000;++k){double b=k*visibleGrid;double t=ba::beatTime(b,snap.state,snap.beats);if(t>std::min(left+span,snap.duration))break;bool whole=std::abs(b-std::round(b))<.00001;bool bar=whole&&((long long)std::llround(b)%4==0);int x=(int)timeX(t);g.setColour(Colour(bar?0xff777777:whole?0xff484848:0xff242424));g.drawVerticalLine(x,(float)bounds.getY(),(float)bounds.getBottom());if(bar&&bounds.getWidth()*beat*4/span>=30){g.setColour(Colour(0xffbbbbbb));g.setFont(TerminalLook::mono(10.f));g.drawText(String((int)std::llround(b/4)+1),x+2,bounds.getY(),30,12,Justification::centredLeft);}}
  if(snap.waveMedia&&snap.waveMedia->audio.getNumSamples()>0&&span<12.0){const auto& audio=snap.waveMedia->audio;const double rate=snap.waveMedia->rate;const int len=audio.getNumSamples();auto* l=audio.getReadPointer(0);auto* r=audio.getReadPointer(1);for(int px=0;px<bounds.getWidth();++px){double t0=left+span*px/std::max(1,bounds.getWidth()),t1=left+span*(px+1)/std::max(1,bounds.getWidth());if(t0>=snap.duration)break;int a=std::clamp((int)std::floor(t0*rate),0,len-1),b=std::clamp((int)std::ceil(t1*rate),a+1,len);float lo=0,hi=0;for(int j=a;j<b;++j){lo=std::min(lo,std::min(l[j],r[j]));hi=std::max(hi,std::max(l[j],r[j]));}Colour waveColour(0xffc4c4c4);if(!snap.bands.empty()){auto idx=std::clamp((int)((t0+t1)*.5/snap.duration*snap.bands.size()),0,(int)snap.bands.size()-1);const auto& e=snap.bands[(size_t)idx];float low=std::sqrt(std::max(0.f,e[0])),mid=std::sqrt(std::max(0.f,e[1])),high=std::sqrt(std::max(0.f,e[2]));float total=low+mid+high;if(total>1e-9f){waveColour=Colour::fromFloatRGBA((.87f*low+.40f*mid+.44f*high)/total,(.40f*low+.81f*mid+.73f*high)/total,(.33f*low+.55f*mid+.93f*high)/total,1.f);}}g.setColour(waveColour);float x=(float)(bounds.getX()+px),cy=(float)bounds.getCentreY(),scale=bounds.getHeight()*.42f;g.drawLine(x,cy-hi*scale,x,cy-lo*scale,1.f);}return;}
  const int n=(int)snap.overview.size();int i0=std::clamp((int)std::floor(left*n/snap.duration),0,n),i1=std::clamp((int)std::ceil((left+span)*n/snap.duration)+1,0,n);for(int i=i0;i<i1;++i){double t=snap.duration*i/(double)snap.overview.size();if(t<left||t>left+span)continue;float x=timeX(t),h=std::min(1.f,snap.overview[i])*bounds.getHeight()*.42f;float width=std::max(1.f,(float)(bounds.getWidth()*snap.duration/(span*snap.overview.size())));g.setColour(Colour(0xff777777));g.drawLine(x,bounds.getCentreY()-h,x,bounds.getCentreY()+h,width);if(i<(int)snap.bands.size()){const auto& b=snap.bands[i];float total=std::max(.000001f,std::max(b[0],std::max(b[1],b[2])));const uint32_t colors[]={0xffdf6654,0xff65ce8c,0xff71b9ec};for(int k=0;k<3;++k){float bh=h*std::clamp(b[k]/total,0.f,1.f)*(1.f-.18f*k);g.setColour(Colour(colors[k]));g.drawLine(x,bounds.getCentreY()-bh,x,bounds.getCentreY()+bh,width);}}}

}
 }
 void paintPadMarkers(Graphics& g){
  Graphics::ScopedSaveState clip(g);g.reduceClipRegion(waveRect);
  const float top=(float)waveRect.getY()+14.f,bottom=(float)waveRect.getBottom()-4.f;
  if(bottom<=top)return;
  // Pad colours represent stored chop boundaries, never the growing playback trace.
  // The existing green playhead independently shows the actual source position.
  const int playing=shownPlayback.active?shownPlayback.pad:-1;
  auto draw=[&](int i,const ba::Chop& c,bool chosen,bool active,bool endpoints){
   if(c.end<=c.start)return;
   const float x=timeX(c.start),z=timeX(c.end),l=(float)waveRect.getX(),r=(float)waveRect.getRight();
   if(z<=l||x>=r)return;
   const float a=std::max(x,l),b=std::min(z,r),w=b-a;
   const auto colour=padColour(i);const bool focus=chosen||active;
   if(!endpoints){
   g.setColour(colour.withAlpha(active?.32f:chosen?.24f:.13f));g.fillRect(a,top,w,bottom-top);
   g.setColour(colour.withAlpha(focus?1.f:.85f));
   const float edge=focus?2.f:1.f;
   g.fillRect(a,top,w,edge);g.fillRect(a,bottom-edge,w,edge);
   if(w>=34.f&&bottom-top>=24.f){g.setFont(TerminalLook::mono(10.f));g.drawText(String(i+1).paddedLeft('0',2),(int)a+3,(int)top+4,std::max(1,(int)w-6),12,Justification::centredLeft,false);}
   return;
   }
   // Paint endpoints above ALL region fills; starts and ends occupy different
   // vertical lanes so adjacent pads cannot hide each other's boundary colours.
   g.setColour(colour);
   const float mid=(top+bottom)*.5f;
   if(x>=l&&x<r){const float q=std::min(2.f,w);g.fillRect(a,top,q,mid-top);g.fillRect(a,top,std::min(6.f,w),4.f);}
   if(z>l&&z<=r+.001f){const float q=std::min(2.f,w);g.fillRect(b-q,mid,q,bottom-mid);g.fillRect(b-std::min(6.f,w),bottom-4.f,std::min(6.f,w),4.f);}
  };
  const int count=(int)snap.state.chops.size();
  for(bool endpoints : {false,true}){
   for(int i=0;i<count;++i)if(i!=selected&&i!=playing)draw(i,snap.state.chops[i],false,false,endpoints);
   if(playing>=0&&playing<count&&playing!=selected)draw(playing,snap.state.chops[playing],false,true,endpoints);
   if(selected>=0&&selected<count)draw(selected,dragging?dragChop:snap.state.chops[selected],true,selected==playing,endpoints);
  }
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
  place(bpm,ba::ui::Bpm);place(half,ba::ui::Half);place(doubleB,ba::ui::Double);place(sync,ba::ui::Sync);place(playMode,ba::ui::Gate);if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone){auto hr=area(ba::ui::HostLabel);hostBpmBox.setBounds(hr.removeFromRight(64).withHeight(std::max(hr.getHeight(),22)));pianoRollButton.setBounds(getWidth()-345,8,110,22);exportButton.setBounds(getWidth()-475,8,120,22);}place(mono,ba::ui::Mono);place(snapButton,ba::ui::Snap);place(zoomOut,ba::ui::ZoomOut);place(zoomIn,ba::ui::ZoomIn);
  place(mode,ba::ui::Mode);place(count,ba::ui::Count);place(step,ba::ui::Step);place(find,ba::ui::Find);place(variation,ba::ui::Variation);
  auto statusButtons=area(ba::ui::Status);engineMenu.setBounds(statusButtons.removeFromRight(104));statusButtons.removeFromRight(4);onlineButton.setBounds(statusButtons.removeFromRight(154));statusButtons.removeFromRight(4);recentButton.setBounds(statusButtons.removeFromRight(142));place(stemImport,ba::ui::StemImport);place(stemButtons[0],ba::ui::Vocals);place(stemButtons[1],ba::ui::Melody);place(stemButtons[2],ba::ui::Bass);place(stemButtons[3],ba::ui::Drums);for(int i=0;i<4;++i)place(stemFaders[i],static_cast<ba::ui::Id>(ba::ui::StemGain0+i));
  place(bank,ba::ui::Bank);place(pages,ba::ui::Pages);place(sourcePlay,ba::ui::SourcePlay);place(sourceRestart,ba::ui::SourceRestart);
  for(int i=0;i<16;++i)if(pads[i])place(*pads[i],static_cast<ba::ui::Id>(ba::ui::Pad0+i));if(videoOnly)videoFull.setBounds(getWidth()-116,8,108,28);firstLaunch.setBounds(getLocalBounds().withSizeKeepingCentre(std::min(570,getWidth()-32),420));onlinePage.setBounds(getLocalBounds().withSizeKeepingCentre(std::min(650,getWidth()-32),448));
 }
 double viewSpan()const{return std::max(.001,snap.duration/zoom);}
 float timeX(double t)const{return (float)(waveRect.getX()+waveRect.getWidth()*(t-viewStart)/viewSpan());}
 double mouseTime(int x)const{return std::clamp(viewStart+(x-waveRect.getX())*viewSpan()/std::max(1,waveRect.getWidth()),0.,snap.duration);}
 double cutTime(double t)const{return snap.state.snap?std::clamp(ba::snapGrid(t,snap.state,snap.beats,step.getText().getDoubleValue()),0.,snap.duration):t;}
 int cursorX(double pos) const {if(!std::isfinite(pos)||pos<0||pos<viewStart||pos>viewStart+viewSpan()||waveRect.isEmpty())return -1;return std::clamp((int)timeX(pos),waveRect.getX(),waveRect.getRight()-1);}
 void repaintCursor(int x){if(x>=0)repaint(juce::Rectangle<int>(x-6,waveRect.getY(),13,waveRect.getHeight()).getIntersection(waveRect));}
 void setFollow(bool on){followEnabled=on;follow.setButtonText(on?"FOLLOW ON":"FOLLOW OFF");follow.setColour(TextButton::buttonColourId,Colour(on?0xff255b25:0xff161616));if(on&&snap.duration>0&&cursorTime>=0){viewStart=ba::ui::followStart(viewStart,viewSpan(),snap.duration,cursorTime);repaint(waveRect);}}
 void changeZoom(double factor){if(snap.duration<=0)return;double center=followEnabled&&cursorTime>=0?cursorTime:viewStart+viewSpan()/2;zoom=std::clamp(zoom*factor,1.,std::max(64.,snap.duration/.02));viewStart=std::clamp(center-viewSpan()/2,0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}
 void mouseWheelMove(const MouseEvent& e,const MouseWheelDetails& d)override{if(videoOnly||!waveRect.contains(e.getPosition())||snap.duration<=0)return;if(e.mods.isShiftDown()||std::abs(d.deltaX)>std::abs(d.deltaY)){setFollow(false);double delta=std::abs(d.deltaX)>std::abs(d.deltaY)?d.deltaX:d.deltaY;viewStart=std::clamp(viewStart-delta*viewSpan(),0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}else changeZoom(d.deltaY>0?1.5:1./1.5);}
 void mouseDown(const MouseEvent& e)override{
  if(videoOnly||!waveRect.contains(e.getPosition())||snap.duration<=0||snap.busy)return;
  if(e.mods.isPopupMenu()){showMergeMenu(mouseTime(e.x));return;}
  double t=mouseTime(e.x);if(e.mods.isCtrlDown()&&e.mods.isShiftDown()){proc.edit([t](auto&s){s.setPhase(t);});return;}
  int best=-1;dragEdge=0;double distance=7.;for(int i=0;i<(int)snap.state.chops.size();++i){const auto& c=snap.state.chops[i];if(c.end<=c.start)continue;double d=std::abs(timeX(c.start)-e.x);if(d<distance){best=i;distance=d;dragEdge=e.mods.isCtrlDown()?3:0;}if(i==selected){double edge=std::abs(timeX(c.end)-e.x);if(edge<distance){best=i;distance=edge;dragEdge=1;}}}
  if(best<0){if(selected>=0&&selected<(int)snap.state.chops.size()){const auto& c=snap.state.chops[selected];if(t>=c.start&&t<c.end){best=selected;dragEdge=2;}}if(best<0){for(int i=0;i<(int)snap.state.chops.size();++i){const auto& c=snap.state.chops[i];if(t>=c.start&&t<c.end){best=i;dragEdge=2;break;}}}}if(best<0){navDrag=true;navStartX=e.x;navStartView=viewStart;navTime=t;return;}
  selected=best;int b=best/128;page=(best%128)/16;pages.setSelectedId(page+1,dontSendNotification);
  if(snap.state.bank!=b){proc.edit([b](auto&s){if(s.state().bank!=b)s.setBank(b);});snap.state.bank=b;bank.setSelectedId(b+1,dontSendNotification);}
  setFollow(false);dragPad=snap.state.chops[best].locked?-1:best;dragAnchor=t;dragStartX=e.position.x;dragSecondsPerPixel=viewSpan()/std::max(1,waveRect.getWidth());dragChop=snap.state.chops[best];dragOriginal=dragChop;updatePads();
 }
 void mouseDrag(const MouseEvent& e)override{if(navDrag){if(e.mouseWasDraggedSinceMouseDown()){setFollow(false);viewStart=std::clamp(navStartView-(e.x-navStartX)*viewSpan()/std::max(1,waveRect.getWidth()),0.,std::max(0.,snap.duration-viewSpan()));invalidateWave();}return;}if(dragPad<0||!e.mouseWasDraggedSinceMouseDown())return;dragging=true;dragStep=(snap.state.snap&&e.mods.isShiftDown()&&!e.mods.isAltDown())?step.getText().getDoubleValue():0.;double delta=(e.position.x-dragStartX)*dragSecondsPerPixel;double dest=dragOriginal.start+delta;if(dragEdge==3){double start=dest;if(dragStep>0)start=ba::snapGrid(start,snap.state,snap.beats,dragStep);if(dragOriginal.end>=.015)dragChop.start=std::clamp(start,0.,dragOriginal.end-.015);repaint(waveRect);return;}if(dragEdge==1){double end=dragOriginal.end+delta;if(dragStep>0)end=ba::snapGrid(end,snap.state,snap.beats,dragStep);if(snap.duration>=dragOriginal.start+.015)dragChop.end=std::clamp(end,dragOriginal.start+.015,snap.duration);repaint(waveRect);return;}ba::Chop next;if(ba::planPadMove(snap.state,snap.beats,snap.duration,dragPad,dest,dragStep,next))dragChop=next;repaint(waveRect);}
 void mouseUp(const MouseEvent& e)override{if(navDrag){navDrag=false;if(!e.mouseWasDraggedSinceMouseDown()){setFollow(false);proc.seekSource(navTime);}return;}if(dragging&&dragPad>=0){int i=dragPad;double t=dragChop.start,sub=dragStep;if(dragEdge==1||dragEdge==3){double end=dragChop.end;if(std::abs(end-dragOriginal.end)>1e-8||std::abs(t-dragOriginal.start)>1e-8)proc.edit([i,t,end](auto&s){s.setRange(i,t,end);});}else if(std::abs(t-dragOriginal.start)>1e-8)proc.edit([i,t,sub](auto&s){s.moveOnGrid(i,t,sub);});}dragging=false;dragPad=-1;repaint(waveRect);}

 bool keyPressed(const KeyPress& k)override{
 if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone&&k==KeyPress::spaceKey){if(proc.rollWindow&&proc.rollWindow->isPlaying()){proc.rollWindow->togglePlay();return true;}if(sourcePlay.isEnabled()){sourcePlay.triggerClick();return true;}return false;}
 if(k.getKeyCode()==KeyPress::escapeKey&&videoOnly){setVideoOnly(false);return true;}if(k.getModifiers().isCtrlDown()&&(k.getKeyCode()=='Z'||k.getKeyCode()=='z')){proc.edit([&](auto&s){if(k.getModifiers().isShiftDown())s.redo();else s.undo();});return true;}if(k.getModifiers().isCtrlDown()&&(k.getKeyCode()=='Y'||k.getKeyCode()=='y')){proc.edit([](auto&s){s.redo();});return true;}return false;}
 void parentHierarchyChanged()override{if(proc.wrapperType!=juce::AudioProcessor::wrapperType_Standalone)return;auto* t=getTopLevelComponent();if(t==nullptr||t==this)return;if(listenedTop.getComponent()==t)return;if(auto* old=listenedTop.getComponent())old->removeKeyListener(&spaceListener);t->addKeyListener(&spaceListener);listenedTop=t;}
private:
 ba_roll::RollWindow& rollWin(bool show){if(proc.rollWindow){if(show)proc.rollWindow->showAgain();return *proc.rollWindow;}auto& p=proc;proc.rollWindow=std::make_unique<ba_roll::RollWindow>(ba_install::root().getChildFile("standalone-roll.txt"),[&p](const MidiMessage& m){p.rollMidi.addMessageToQueue(m);},[&p]{return p.hostBpm.load();},[&p]{return p.midiBase.load();});proc.rollWindow->onExport=[&p](int fmt,std::vector<ba_roll::Note> n,int bars){p.exportLoopAsync(fmt,std::move(n),bars);};if(!show)proc.rollWindow->setVisible(false);return *proc.rollWindow;}
 struct SpaceListener final:KeyListener{Editor& o;explicit SpaceListener(Editor& e):o(e){}bool keyPressed(const KeyPress& k,Component*)override{return o.keyPressed(k);}} spaceListener{*this};
 Component::SafePointer<Component> listenedTop;
 static void configureMouseOnly(Component& c){
  if(dynamic_cast<TextEditor*>(&c)!=nullptr)return;
  c.setWantsKeyboardFocus(false);c.setMouseClickGrabsKeyboardFocus(false);
  for(int i=0;i<c.getNumChildComponents();++i)if(auto* child=c.getChildComponent(i))configureMouseOnly(*child);
 }
 // The grid is a mouse-only surface. Return keyboard ownership to the host
 // after a grid gesture, without synthesising transport keys or stealing focus globally.
 void releaseGridKeyboardFocus(){
  // Standalone keeps keyboard focus so Space can play and pause.
  if(proc.wrapperType==juce::AudioProcessor::wrapperType_Standalone) return;
  // Do not dismiss active text input or a modal popup.
  if(Component::getCurrentlyModalComponent()!=nullptr) return;
  auto* current=Component::getCurrentlyFocusedComponent();
  if(current && (current==this || isParentOf(current)))
   for(auto* c=current;c && c!=this;c=c->getParentComponent())
    if(dynamic_cast<TextEditor*>(c)!=nullptr && c->isMouseButtonDown()) return;
 #if JUCE_WINDOWS
  if(auto* peer=getPeer()){
   auto hwnd=static_cast<HWND>(peer->getNativeHandle());
   auto focused=GetFocus();
   if(hwnd && focused && (focused==hwnd || IsChild(hwnd,focused))){
    auto parent=GetParent(hwnd);
    if(hasKeyboardFocus(true)) giveAwayKeyboardFocus();
    auto now=GetFocus();
    if(now && now!=hwnd && !IsChild(hwnd,now))return;
    if(parent && IsWindow(parent) && GetWindowThreadProcessId(parent,nullptr)==GetCurrentThreadId()) SetFocus(parent);
   }
  }
 #endif
  if(hasKeyboardFocus(true)) giveAwayKeyboardFocus();
 }
 static bool isMediaFile(const File& f){return f.existsAsFile()&&f.hasFileExtension("wav;mp3;flac;aiff;aif;m4a;mp4;mov;mkv;avi;webm;m4v;ogg");}
 bool detachedVisible()const{return proc.detachedWindow&&proc.detachedWindow->isDetached();}
 void toggleDetached(){if(detachedVisible()){proc.detachedWindow->closeButtonPressed();}else if(snap.video){proc.refreshVideoFeed();if(!proc.detachedWindow)proc.detachedWindow=std::make_shared<DetachedVideo>(proc.videoFeed);proc.detachedWindow->showVideo(frame);}syncDetachedButton();}
 void syncDetachedButton(){bool visible=detachedVisible();if(visible!=wasDetached){wasDetached=visible;loader.clear();videoDetach.setButtonText(visible?"REATTACH":"DETACH");repaint(videoRect);}videoDetach.setEnabled(snap.video||visible);}
 void setVideoOnly(bool value){if(value&&detachedVisible()){proc.detachedWindow->closeButtonPressed();syncDetachedButton();}videoOnly=value;for(int i=0;i<getNumChildComponents();++i){auto* c=getChildComponent(i);if(c!=&videoFull&&c!=&firstLaunch&&c!=&onlinePage)c->setVisible(!value);if((c==&firstLaunch||c==&onlinePage)&&value)c->setVisible(false);}videoFull.setButtonText(value?"EXIT VIDEO":"FULL VIDEO");resized();repaint();}
 void fileAction(int action,int ix=-1){
  if(snap.busy||(action!=4&&!snap.waveMedia))return;auto identity=snap.waveMedia;
  String name=action==1?"pad-"+String(ix+1)+".wav":action==2?"PALM-pads.mid":"PALM-sample.palmkit";
  String pattern=action==1?"*.wav":action==2?"*.mid":"*.palmkit";
  chooser=std::make_unique<FileChooser>(action==4?"Open sample kit":"Export",File::getSpecialLocation(File::userDocumentsDirectory).getChildFile(name),pattern);
  Component::SafePointer<Editor> safe(this);chooser->launchAsync((action==4?FileBrowserComponent::openMode:FileBrowserComponent::saveMode|FileBrowserComponent::warnAboutOverwriting)|FileBrowserComponent::canSelectFiles,[safe,action,ix,identity](const FileChooser& f){
   if(!safe.getComponent()||f.getResult()==File()||safe->snap.waveMedia!=identity||safe->proc.isImportBusy())return;auto dest=f.getResult();
   if(action!=4){auto extension=action==1?".wav":action==2?".mid":".palmkit";auto adjusted=dest.withFileExtension(extension);if(adjusted!=dest&&adjusted.existsAsFile()){safe->proc.showStatus("Choose the existing file explicitly to overwrite it");return;}dest=adjusted;}
   if(action==1){safe->proc.exportSourceSlice(ix,identity,dest.withFileExtension(".wav"),false);return;}
   if(action==2){dest=dest.withFileExtension(".mid");MidiMessageSequence seq;double tick=0;const auto& st=safe->snap.state;auto& beats=safe->snap.beats;int first=st.bank*128+safe->page*16;for(int j=first;j<first+16;++j){if(!ba::playablePad(st,j))continue;auto c=st.chops[j];double length=std::max(1.,std::round((ba::beatIndex(c.end,st,beats)-ba::beatIndex(c.start,st,beats))*480.));int note=ba::midiNoteForPad(j%128,safe->proc.midiBase.load());auto on=MidiMessage::noteOn(1,note,(uint8)100);on.setTimeStamp(tick);seq.addEvent(on);auto off=MidiMessage::noteOff(1,note);off.setTimeStamp(tick+length);seq.addEvent(off);tick+=length;}if(tick==0){safe->proc.showStatus("No playable pads to export");return;}seq.updateMatchedPairs();MidiFile midi;midi.setTicksPerQuarterNote(480);midi.addTrack(seq);TemporaryFile temp(dest);auto out=temp.getFile().createOutputStream();bool ok=out&&out->openedOk()&&midi.writeTo(*out);out.reset();if(ok)ok=temp.overwriteTargetFileWithTemporary();safe->proc.showStatus(ok?"MIDI sequence exported / current page":"MIDI export failed");return;}
   if(action==3){MemoryBlock block;safe->proc.getStateInformation(block);safe->proc.showStatus(dest.withFileExtension(".palmkit").replaceWithData(block.getData(),block.getSize())?"Kit saved / media paths referenced":"Kit save failed");return;}
   if(action==4)safe->proc.loadSampleKit(dest);
  });
 }
 int padIndexFor(Component* c)const{for(int i=0;i<16;++i)if(pads[i]&&pads[i].get()==c)return snap.state.bank*128+page*16+i;return -1;}
 void showSourceTools(){PopupMenu menu;menu.addSectionHeader("SOURCE TOOLS");menu.addItem(1,"Estimate musical key",snap.duration>0);menu.addItem(2,"Save sample kit...",snap.duration>0);menu.addItem(3,"Open sample kit...",!snap.busy);menu.addItem(4,"Export current page MIDI...",snap.duration>0);Component::SafePointer<Editor> safe(this);menu.showMenuAsync(PopupMenu::Options(),[safe](int id){if(!safe.getComponent())return;if(id==1)safe->proc.detectKey();else if(id==2)safe->fileAction(3);else if(id==3)safe->fileAction(4);else if(id==4)safe->fileAction(2);});}
 void showMergeMenu(double t,int requested=-1){
  int ix=requested;auto contains=[&](int i){return ba::playablePad(snap.state,i)&&t>=snap.state.chops[i].start&&t<=snap.state.chops[i].end;};
  if(ix<0){if(contains(selected))ix=selected;else for(int i=snap.state.bank*128;i<std::min((int)snap.state.chops.size(),snap.state.bank*128+128);++i)if(contains(i)){ix=i;break;}}
  if(!ba::playablePad(snap.state,ix)){showSourceTools();return;}
  const auto original=snap.state.chops[ix];bool unlocked=!original.locked;
  const int before=ba::mergeNeighbour(snap.state,ix,false),after=ba::mergeNeighbour(snap.state,ix,true);
  PopupMenu m,cut,edit,pitchMenu,gainMenu,panMenu,attackMenu,releaseMenu,chokeMenu,stem,process,exportMenu;
  m.addSectionHeader("PAD "+String(ix+1)+" / MIDI "+String(ba::midiNoteForPad(ix%128,proc.midiBase.load())));
  cut.addItem(4,"Split at cursor",unlocked&&!original.reverse&&t-original.start>=.015&&original.end-t>=.015);cut.addItem(5,"Align start to nearby attack",unlocked&&!original.reverse);cut.addSeparator();cut.addItem(1,"Merge with previous",before>=0);cut.addItem(2,"Merge with next",after>=0);m.addSubMenu("Cut & merge",cut);
  for(int n=-24;n<=24;++n)pitchMenu.addItem(100+n+24,String(n)+" st",unlocked,std::abs(original.pitch-n)<.01);
  for(int n=-24;n<=12;n+=3)gainMenu.addItem(200+(n+24)/3,String(n)+" dB",unlocked,std::abs(original.gain-std::pow(10.,n/20.))<.005);
  for(int n=-4;n<=4;++n)panMenu.addItem(300+n+4,n==0?String("Center"):String(n<0?"L ":"R ")+String(std::abs(n)*25)+"%",unlocked,std::abs(original.pan-n/4.)<.01);
  const double times[]={-1,0,2,5,10,20,50,100,250,500};for(int j=0;j<10;++j){auto label=j==0?String("Default"):String(times[j],0)+" ms";attackMenu.addItem(400+j,label,unlocked,original.attackMs==times[j]);releaseMenu.addItem(420+j,label,unlocked,original.releaseMs==times[j]);}
  for(int j=0;j<=8;++j)chokeMenu.addItem(440+j,j==0?String("Off"):String("Group ")+String(j),unlocked,original.choke==j);
  edit.addSubMenu("Pitch / "+String(original.pitch,1)+" st",pitchMenu);edit.addSubMenu("Gain",gainMenu);edit.addSubMenu("Pan",panMenu);edit.addSubMenu("Attack",attackMenu);edit.addSubMenu("Release",releaseMenu);edit.addSubMenu("Choke group",chokeMenu);edit.addItem(6,"Reset pad settings",unlocked);m.addSubMenu("Edit pad",edit);
  if(!snap.hasStems)stem.addItem(509,"Separate stems first / original until ready",false);stem.addItem(500,"Follow global stems",unlocked,original.stemMask<0);stem.addItem(501,"All stems",unlocked,original.stemMask==15);const char* names[]={"Vocals","Other / melody","Bass","Drums"};for(int j=0;j<4;++j)stem.addItem(502+j,String(names[j]),unlocked,original.stemMask>=0&&(original.stemMask&(1<<j)));stem.addItem(506,"Mute all stems",unlocked,original.stemMask==0);m.addSubMenu("Stem routing",stem);
  process.addItem(7,"Zero crossing (nearby)",unlocked);process.addItem(8,"Normalize source peak / -1 dBFS",unlocked);process.addItem(9,"Soft transitions / 8 ms",unlocked,original.attackMs==8&&original.releaseMs==8);process.addItem(10,"Restore default fades",unlocked);m.addSubMenu("Audio processing",process);
  exportMenu.addItem(11,"Export original slice WAV...",true);exportMenu.addItem(12,"Prepare WAV / Alt-drag pad",true);exportMenu.addItem(13,"Export page MIDI...",true);exportMenu.addItem(14,"Save sample kit...",true);exportMenu.addItem(15,"Open sample kit...",true);m.addSubMenu("Export / kits",exportMenu);m.addItem(16,"Estimate source key");m.addItem(17,original.locked?"Unlock pad":"Lock pad");
  auto media=snap.waveMedia;Component::SafePointer<Editor> safe(this);
  m.showMenuAsync(PopupMenu::Options(),[safe,ix,before,after,media,original,t](int choice){
   if(!safe.getComponent()||safe->snap.waveMedia!=media||safe->proc.isImportBusy()||choice<=0)return;auto& e=*safe.getComponent();
   if(choice==7){e.proc.fixZeroCrossing(ix,media);return;}if(choice==8){e.proc.normalizePad(ix,media);return;}if(choice==11){e.fileAction(1,ix);return;}if(choice==12){auto file=File::getSpecialLocation(File::tempDirectory).getChildFile("PALM-pad-"+Uuid().toString()+".wav");e.proc.exportSourceSlice(ix,media,file,true);return;}if(choice==13){e.fileAction(2);return;}if(choice==14){e.fileAction(3);return;}if(choice==15){e.fileAction(4);return;}if(choice==16){e.proc.detectKey();return;}
   e.proc.edit([=](auto& session){const auto& state=session.state();if(!ba::playablePad(state,ix)||state.chops[ix].start!=original.start||state.chops[ix].end!=original.end)return;
    if(choice==17){session.toggleLock(ix);return;}if(choice==1||choice==2){int other=choice==1?before:after;if(other>=0&&ba::mergeNeighbour(state,ix,choice==2)==other)session.mergePads(ix,other);return;}if(choice==4){session.splitPad(ix,t);return;}if(choice==5){session.alignPadToAttack(ix);return;}
    auto c=state.chops[ix];const double times[]={-1,0,2,5,10,20,50,100,250,500};if(choice==6){c.pitch=0;c.gain=1;c.pan=0;c.attackMs=c.releaseMs=-1;c.stemMask=-1;c.choke=0;}
    else if(choice==9){c.attackMs=c.releaseMs=8;}else if(choice==10){c.attackMs=c.releaseMs=-1;}
    else if(choice>=100&&choice<=148)c.pitch=choice-124;else if(choice>=200&&choice<=212)c.gain=(float)std::pow(10.,((choice-200)*3-24)/20.);else if(choice>=300&&choice<=308)c.pan=(choice-304)/4.f;else if(choice>=400&&choice<410)c.attackMs=times[choice-400];else if(choice>=420&&choice<430)c.releaseMs=times[choice-420];else if(choice>=440&&choice<=448)c.choke=choice-440;else if(choice==500)c.stemMask=-1;else if(choice==501)c.stemMask=15;else if(choice>=502&&choice<=505)c.stemMask=(c.stemMask<0?15:c.stemMask)^(1<<(choice-502));else if(choice==506)c.stemMask=0;else return;session.setPadSettings(ix,c);
   });
  });
 }
 void showRhythm(){PopupMenu m;m.addItem(1,"Reanalyse audio");m.addItem(2,tapMode?"Finish TAP BPM":"TAP BPM (play source first)");m.addItem(3,"Search BPM online");Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&bpmOnline),[safe](int choice){if(!safe.getComponent())return;if(choice==2){safe->tapMode=!safe->tapMode;safe->taps.clear();safe->bpmOnline.setButtonText(safe->tapMode?"TAP BPM":"BPM ANALYSE");}else if(choice==1||choice==3){safe->tapMode=false;safe->taps.clear();safe->bpmOnline.setButtonText("BPM ANALYSE");if(choice==1)safe->proc.reanalyseTempo();else safe->onlinePage.showFor(safe->snap.bpmQuery,safe->snap.identity,true,safe->snap.state.bpm);}});}
 void tapBeat(){if(!proc.sourcePlaying.load()||snap.busy)return;double t=proc.playPos.load();if(!std::isfinite(t)||t<0)return;if(tapIdentity!=snap.identity||(!taps.empty()&&(t-taps.back()>3.2||t<taps.back()))){taps.clear();tapIdentity=snap.identity;}if(!taps.empty()&&t-taps.back()<.15)return;taps.push_back(t);if(taps.size()>12)taps.erase(taps.begin());if(taps.size()<4){bpmOnline.setButtonText("TAP "+String((int)taps.size()));return;}std::vector<double> d;for(size_t i=1;i<taps.size();++i)d.push_back(taps[i]-taps[i-1]);std::sort(d.begin(),d.end());double median=d[d.size()/2],sum=0;int n=0;for(double x:d)if(std::abs(x-median)<median*.15){sum+=x;++n;}if(n<3)return;double value=60*n/sum;if(value<20||value>400)return;double phase=taps.front();proc.edit([value,phase](auto&s){s.setTempo(value);double fitted=s.state().phase;double period=60./value;double delta=std::remainder(fitted-phase,period);s.setPhase(phase+(std::abs(delta)<=.10?delta:0.));});bpmOnline.setButtonText("TAP "+String(value,1));}
 void showStemMenu(){PopupMenu m;const bool idle=!snap.stemBusy&&!proc.engines.running();const bool ready=ba_install::aiReady();m.addSectionHeader("AI STEMS / PROCESSING");m.addItem(10,ready?"Separate sample":"Install AI / first setup",idle&&(!ready||(snap.duration>0&&!snap.busy)));m.addSeparator();m.addItem(1,"AUTO / adaptive",idle,ba_install::stemMode()==1);m.addItem(2,"PERFORMANCE / CPU",idle,ba_install::stemMode()==2);m.addItem(3,"LOW MEMORY / CPU",idle,ba_install::stemMode()==3);
#if JUCE_WINDOWS
  m.addItem(4,"GPU / DirectML preferred",idle,ba_install::stemMode()==4);
#endif
  m.addSeparator();m.addItem(11,"Import existing WAV stems...",idle&&!snap.busy&&snap.duration>0);m.addItem(12,"Setup / cache location...",idle&&!snap.busy);Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&stemImport),[safe](int r){if(!safe.getComponent()||safe->proc.engines.running()||safe->snap.stemBusy)return;if(r>=1&&r<=4){if(!ba_install::setStemMode(r))AlertWindow::showMessageBoxAsync(AlertWindow::WarningIcon,"PALM","Cannot save STEM processing mode.");}else if(r==10){if(!ba_install::aiReady())safe->firstLaunch.show();else if(!safe->snap.busy&&safe->snap.duration>0){safe->proc.engines.clear();safe->proc.importStems(File(),true);}}else if(r==11)safe->chooseStems();else if(r==12)safe->firstLaunch.show();});}
 void showEngines(){PopupMenu m;m.addItem(30,"PALM ENGINE / Check for updates...");m.addSeparator();m.addItem(27,"Smart BPM rounding (new analysis)",true,smartRoundingEnabled());m.addItem(26,"Set first beat at playhead",snap.duration>0&&!snap.busy&&cursorTime>=0);auto candidates=snap.tempoAlternatives;auto identity=snap.identity;if(!candidates.empty()){PopupMenu tempo;for(size_t i=0;i<candidates.size();++i)tempo.addItem(100+(int)i,String(candidates[i],2)+" BPM (estimate)");m.addSubMenu("Alternative BPM estimates",tempo,!snap.busy);}m.addItem(20,"Storage / Cache settings...");m.addItem(22,"MIDI start: C5 / note 60",true,proc.midiBase.load()==60);m.addItem(23,"MIDI start: legacy / note 0",true,proc.midiBase.load()==0);m.addSeparator();bool active=proc.engines.running();m.addItem(11,"Setup / STEM mode / Cache location",!snap.stemBusy&&!snap.busy);m.addItem(1,ba_install::aiReady()?"Repair AI engine (verified model)":"Install AI engine (90.6 MB model)",!active&&!snap.stemBusy);m.addItem(2,ba_install::videoTool().existsAsFile()?"Repair video engine":"Install video engine",!active&&!snap.stemBusy);m.addItem(3,"Cancel installation",active);m.addSeparator();PopupMenu stemModes;
#if JUCE_WINDOWS
stemModes.addItem(4,"AUTO / adaptive",true,ba_install::stemMode()==1);stemModes.addItem(29,"GPU / DirectML preferred",true,ba_install::stemMode()==4);
#else
stemModes.addItem(4,"AUTO / adaptive CPU",true,ba_install::stemMode()==1);
#endif
stemModes.addItem(5,"PERFORMANCE / CPU",true,ba_install::stemMode()==2);stemModes.addItem(28,"LOW MEMORY",true,ba_install::stemMode()==3);m.addSubMenu("STEM processing mode",stemModes,!active&&!snap.stemBusy);m.addItem(10,"Import FL Studio stems (four WAV files)",!active&&!snap.stemBusy&&!snap.busy&&snap.duration>0);m.addItem(6,"Open engine folder");m.addItem(7,"Clear installation message",!active);Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&engineMenu),[safe,candidates=std::move(candidates),identity](int r){if(safe.getComponent()==nullptr)return;auto& p=safe->proc;if(r>=100&&r<100+(int)candidates.size()){if(safe->snap.identity==identity)p.edit([b=candidates[(size_t)(r-100)]](auto& session){session.setTempo(b);});return;}if(r==4||r==5||r==28||r==29){if(!ba_install::setStemMode(r==4?1:r==5?2:r==28?3:4))AlertWindow::showMessageBoxAsync(AlertWindow::WarningIcon,"PALM","Cannot save STEM processing mode.");return;}if(r==27){auto flag=ba_install::root().getChildFile("DISABLE_BPM_ROUNDING.txt");if(flag.existsAsFile())flag.deleteFile();else {flag.getParentDirectory().createDirectory();flag.create();}return;}if(r==24){safe->tapMode=!safe->tapMode;safe->taps.clear();safe->bpmOnline.setButtonText(safe->tapMode?"TAP BPM":"BPM ANALYSE");}else if(r==25)safe->onlinePage.showFor(safe->snap.bpmQuery,safe->snap.identity,true,safe->snap.state.bpm);else if(r==26){double t=safe->cursorTime;p.edit([t](auto&s){s.setPhase(t);});}else if(r==30)safe->onlinePage.showUpdate();else if(r==20)safe->storageMenu();else if(r==21)safe->showRecent();else if(r==22||r==23){p.setMidiBase(r==22?60:0);safe->updatePads();}else if(r==11)safe->firstLaunch.show();else if(r==1)p.engines.start(true);else if(r==2)p.engines.start(false);else if(r==3)p.engines.cancel();else if(r==8)ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").deleteFile();else if(r==9)ba_install::nativeDir().getChildFile("EXTERNAL_ONLY.txt").create();else if(r==10)safe->chooseStems();else if(r==6){auto f=ba_install::root();f.createDirectory();f.startAsProcess();}else if(r==7)p.engines.clear();});}
 void openMedia(const File& f){pendingVideo=File();proc.engines.clear();if(f.hasFileExtension("mp4;mov;mkv;avi;webm;m4v")&&!ba_install::videoTool().existsAsFile()&&ba_install::assets().getChildFile("video/ffmpeg.exe").existsAsFile()){pendingVideo=f;pendingVideoQuality=originalQuality;if(!proc.engines.running())proc.engines.start(false);return;}proc.load(f,{},originalQuality);}
 void storageMenu(){PopupMenu m;m.addSectionHeader("CACHE LOCATION");m.addItem(1,mediaStore().getFullPathName(),false);m.addItem(2,"Change cache location...");m.addItem(3,"Open cache folder",mediaStore().isDirectory());m.addItem(4,"Use default location");m.addSeparator();m.addItem(5,"Recent samples...");Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&engineMenu),[safe](int r){if(!safe.getComponent())return;if(r==2)safe->chooseStorage();else if(r==3)mediaStore().startAsProcess();else if(r==4){if(!selectMediaStore(defaultMediaStore()))AlertWindow::showMessageBoxAsync(AlertWindow::WarningIcon,"PALM","Cannot save cache location.");}else if(r==5)safe->showRecent();});}
 void chooseStorage(){auto start=mediaStore().getParentDirectory();chooser=std::make_unique<FileChooser>("Choose a disk or folder for PALM cache",start);Component::SafePointer<Editor> safe(this);chooser->launchAsync(FileBrowserComponent::openMode|FileBrowserComponent::canSelectDirectories,[safe](const FileChooser& c){if(!safe.getComponent()||c.getResult()==File())return;auto root=c.getResult().getChildFile("PALM Cache/Media");if(!selectMediaStore(root))AlertWindow::showMessageBoxAsync(AlertWindow::WarningIcon,"PALM","Cannot write to this cache location.");else AlertWindow::showMessageBoxAsync(AlertWindow::InfoIcon,"PALM","New imports use the selected disk. Previous samples remain available at their original paths.");});}
 void showRecent(){if(proc.isImportBusy())return;auto samples=recentSamples();PopupMenu m;m.addSectionHeader("RECENT SAMPLES");if(samples.empty())m.addItem(1,"No samples yet",false);int count=std::min(60,(int)samples.size());for(int i=0;i<count;++i){const auto& f=samples[(size_t)i].file;auto title=f.getSiblingFile("title.txt");auto name=f.getFileName();if(f.getParentDirectory().getFileName().startsWith("youtube-")&&title.existsAsFile())name=title.loadFileAsString().trim().substring(0,100)+" / "+f.getFileNameWithoutExtension();bool available=f.existsAsFile();m.addItem(100+i,name+(available?String():String(" [OFFLINE]")),available);}Component::SafePointer<Editor> safe(this);m.showMenuAsync(PopupMenu::Options().withTargetComponent(&open),[safe,samples=std::move(samples),count](int r){if(safe.getComponent()&&r>=100&&r<100+count&&!safe->proc.isImportBusy()){auto f=samples[(size_t)(r-100)].file;if(f.existsAsFile())safe->openMedia(f);}});}
 void chooseMedia(){
  chooser=std::make_unique<FileChooser>("Choose audio or video",File(),"*.wav;*.mp3;*.flac;*.aiff;*.m4a;*.mp4;*.mov;*.mkv;*.avi;*.webm;*.palmkit");
  const Component::SafePointer<Editor> safe(this);
  chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles,
   [safe](const FileChooser& f){if(safe.getComponent()!=nullptr && f.getResult().existsAsFile()){auto file=f.getResult();if(file.hasFileExtension("palmkit"))safe->proc.loadSampleKit(file);else safe->openMedia(file);}});
 }
 void chooseStems(){
  chooser=std::make_unique<FileChooser>("Folder with vocals / other / bass / drums WAV files",File());
  const Component::SafePointer<Editor> safe(this);
  chooser->launchAsync(FileBrowserComponent::openMode | FileBrowserComponent::canSelectDirectories,
   [safe](const FileChooser& f){if(safe.getComponent()!=nullptr && f.getResult().isDirectory())safe->proc.importStems(f.getResult());});
 }
 void refreshPitch(){pitch.setEnabled(!snap.busy&&snap.duration>0);pitchReset.setEnabled(pitch.isEnabled());if(!pitch.isMouseButtonDown())pitch.setValue(snap.state.globalPitch,dontSendNotification);}
 void updatePadColours(){for(int i=0;i<16;++i){int ix=snap.state.bank*128+page*16+i;bool valid=ix<(int)snap.state.chops.size()&&snap.state.chops[ix].end>snap.state.chops[ix].start;auto& p=*pads[i];p.getProperties().set("palmSelected",ix==selected&&valid);p.getProperties().set("palmPlaying",shownPlayback.active&&shownPlayback.pad==ix);p.setColour(TextButton::buttonColourId,valid?padColour(ix):Colour(0xff101010));p.repaint();}}
 void updatePads(){refreshPitch();repaint(waveRect);bool ok=selected>=0&&selected<(int)snap.state.chops.size()&&snap.state.chops[selected].end>snap.state.chops[selected].start&&!snap.busy;audition.setEnabled(ok);for(int i=0;i<16;++i){int ix=snap.state.bank*128+page*16+i;bool valid=ix<(int)snap.state.chops.size()&&snap.state.chops[ix].end>snap.state.chops[ix].start;pads[i]->setButtonText(String(ix+1).paddedLeft('0',3)+"  |  "+String(ba::midiNoteForPad(page*16+i,proc.midiBase.load())));pads[i]->setEnabled(valid&&!snap.busy);}updatePadColours();}

 void timerCallback()override{
  if(!isShowing())return;
  if(isShowing()&&!videoOnly){const auto now=std::chrono::steady_clock::now();if(!titleStarted)titleStarted=now;const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(now-*titleStarted).count();const auto nextTitle=ba::ui::terminalTitleFrame(static_cast<std::uint64_t>(elapsed));if(nextTitle.characters!=titleFrame.characters||nextTitle.cursor!=titleFrame.cursor){titleFrame=nextTitle;repaint(area(ba::ui::Title));}}
  syncDetachedButton();
  bool changed=false;
  if(++tick%6==0||lastSnapshotRevision<0){changed=proc.refreshSnapshot(snap,lastSnapshotRevision);if(changed){
   invalidateWave();
   if(snap.identity!=lastFolder||snap.duration!=lastDuration||snap.filename!=lastSource){lastFolder=snap.identity;lastDuration=snap.duration;lastSource=snap.filename;zoom=ba::ui::initialFollowZoom(snap.duration,snap.state.bpm);viewStart=ba::ui::initialFollowStart(snap.duration,viewSpan(),snap.leadIn);cursorTime=-1;shownPlayback={};lastCursorX=-1;dragging=false;navDrag=false;dragPad=-1;selected=0;page=0;pages.setSelectedId(1,dontSendNotification);frame=Image();loader.clear();lastVideoIndex=0;}
bpm.setEnabled(!snap.bpmProcessing);half.setEnabled(!snap.bpmProcessing);doubleB.setEnabled(!snap.bpmProcessing);if(snap.bpmProcessing){bpm.setText("",false);}else if(!bpm.hasKeyboardFocus(false))bpm.setText(String(snap.state.bpm,2),false);bank.setSelectedId(snap.state.bank+1,dontSendNotification);undo.setEnabled(snap.undo&&!snap.busy);redo.setEnabled(snap.redo&&!snap.busy);find.setEnabled(snap.duration>0&&!snap.busy);open.setEnabled(!snap.busy);recentButton.setEnabled(!snap.busy);for(int i=0;i<4;++i){stemButtons[i].setEnabled(snap.hasStems&&!snap.busy);stemFaders[i].setEnabled(snap.hasStems&&!snap.busy);if(!stemFaders[i].isMouseButtonDown(true)&&!stemFaders[i].hasKeyboardFocus(true))stemFaders[i].setValue(snap.stemLevels[i]*100.,dontSendNotification);stemButtons[i].setColour(TextButton::buttonColourId,snap.hasStems&&(snap.mask&(1<<i))?Colour(0xff255b25):Colour(0xff161616));}sync.setButtonText(snap.state.sync?"SYNC ON":"SYNC OFF");playMode.setSelectedId((int)snap.state.playback+1,dontSendNotification);mono.setButtonText(snap.state.mono?"MONO":"POLY");snapButton.setButtonText(snap.state.snap?"SNAP ON":"SNAP OFF");updatePads();gridAuto.setEnabled(snap.duration>0&&!snap.busy);bpmOnline.setEnabled(snap.duration>0&&!snap.busy);videoFull.setEnabled(snap.video||videoOnly);if(!snap.video&&videoOnly)setVideoOnly(false);syncDetachedButton();   repaint();}}
  if(tick%12==0||lastSnapshotRevision<0){if(firstLaunch.isVisible())firstLaunch.refresh();auto msg=proc.engines.message();int percent=proc.engines.running()?proc.engines.percent():-1;if(percent>=0)msg=String(percent)+"% | "+msg;if(msg!=engineMessage||percent!=shownEngineProgress){engineMessage=msg;shownEngineProgress=percent;repaint(area(ba::ui::Status));}bool install=proc.engines.running(),ready=ba_install::aiReady();if(pendingVideo.existsAsFile()&&!install&&!snap.busy){auto f=pendingVideo;pendingVideo=File();if(ba_install::videoTool().existsAsFile()){proc.engines.clear();proc.load(f,{},pendingVideoQuality);}}stemImport.setButtonText(snap.stemBusy?"CANCEL STEMS":install?"CANCEL INSTALL":ready?"AI STEMS":"INSTALL AI");stemImport.setEnabled(snap.stemBusy||install||!snap.busy);}
  int videoPercent=proc.videoCacheProgress.load();if(videoPercent!=shownVideoProgress){shownVideoProgress=videoPercent;if(videoOnly)repaint();else repaint(videoRect);}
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
 TerminalLook terminal;Processor& proc;FirstLaunch firstLaunch;OnlinePage onlinePage;Snapshot snap;ba::ui::Layout geometry{};juce::Rectangle<int> videoRect,waveRect;TextButton open,recentButton,find,undo,redo,half,doubleB,sync,mono,snapButton,zoomOut,zoomIn,audition,stemImport,videoFull,videoDetach,videoQuality,bpmOnline,pitchReset,gridAuto,follow,engineMenu,onlineButton,sourcePlay,sourceRestart,pianoRollButton,exportButton;std::array<TextButton,4> stemButtons;std::array<Slider,4> stemFaders;ComboBox mode,count,step,bank,pages,playMode;TextEditor bpm,hostBpmBox;Slider variation,pitch;std::array<std::unique_ptr<TextButton>,16> pads;std::unique_ptr<FileChooser> chooser;bool rememberSize=false;bool wasDetached=false;int lastVideoIndex=0;int shownVideoProgress=-1,shownEngineProgress=-1;int page=0,selected=0;PlaybackDisplay shownPlayback;double zoom=1,viewStart=0,lastDuration=0,cursorTime=-1,waveCacheLeft=0,waveCacheSpan=0;String lastSource,engineMessage;bool navDrag=false;int navStartX=0;double navStartView=0,navTime=0;double dragAnchor=0,dragStep=0,dragStartX=0,dragSecondsPerPixel=0;int dragEdge=0;bool tapMode=false;std::vector<double> taps;File tapIdentity;int dragPad=-1;ba::Chop dragChop,dragOriginal;bool dragging=false,videoOnly=false,originalQuality=true,dropHover=false,followEnabled=true;Image frame,waveCache;FrameLoader loader;File lastFolder,pendingVideo;bool pendingVideoQuality=true;int lastSnapshotRevision=-1,lastCursorX=-1;unsigned int tick=0;double lastHost=-1;
};
AudioProcessorEditor* Processor::createEditor(){return new Editor(*this);}
}
AudioProcessor* JUCE_CALLTYPE createPluginFilter(){return new Processor();}
