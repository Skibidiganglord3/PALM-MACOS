#pragma once
#include <vector>
#include <algorithm>
#include <cmath>
#include <array>
#include <cstdint>
#include <random>
#include <string>
namespace ba {
struct Peak { double time=0, strength=0, low=0, mid=0, high=0; };
struct Analysis { double duration=0, bpm=120, phase=0, confidence=0; std::vector<Peak> peaks; std::vector<double> beats; double leadIn=0; bool attackAligned=false; std::vector<double> tempoAlternatives; };
Analysis analyse(const std::vector<float>& mono, double sampleRate,bool modern=true,bool consensus=true,bool reworked=false,bool adaptiveV5=false,bool adaptiveV6=false,bool adaptiveV7=false);
double roundedTempo(const Analysis&);
struct TempoFit {double bpm=120,phase=0,score=0,support=0;bool accepted=false;};
TempoFit verifyTempoReference(const Analysis&,double bpm);
std::string youtubeVideoId(const std::string& url);
enum class Mode { Find, Slicer, Random, Transient };
struct Chop { double start=0, end=0; bool locked=false, reverse=false; float gain=1; double pitch=0; bool customRange=false, reverseSlice=false; float pan=0; double attackMs=-1, releaseMs=-1; int stemMask=-1, choke=0; };
void sanitizePad(Chop&);
bool zeroCrossing(Chop&, const float*, const float*, int, double);
float normalizedPadGain(const Chop&,const float*,const float*,int,double,float target=.89125f);
struct KeyEstimate {int root=-1; bool minor=false; double confidence=0;};
KeyEstimate estimateKey(const float*,const float*,int,double);
enum class Playback { Continuous, Gate, OneShot, SliceGate };
double snapTime(double time,double bpm,double phase,double step);
struct State { double bpm=120, phase=0; bool sync=true, gate=false; Playback playback=Playback::Continuous; bool mono=true, snap=true; int bank=0; std::vector<Chop> chops; bool adaptive=false; double globalPitch=0; bool manualGrid=false; };
// A beat map is expressed in original-media seconds; fractional beats interpolate.
double effectivePitch(const State&, const Chop&);
double beatTime(double beat,const State&,const std::vector<double>&);
double beatIndex(double time,const State&,const std::vector<double>&);
double snapGrid(double time,const State&,const std::vector<double>&,double step);
struct Result { int changed=0; bool exhausted=false; std::string message; };
bool planPadMove(const State&,const std::vector<double>&,double duration,int pad,double target,double step,Chop& result);
int mergeNeighbour(const State&,int pad,bool next);
class Session {
public:
    void reset(Analysis a);
    const Analysis& analysis() const { return a_; }
    const State& state() const { return history_[cursor_]; }
    void commit(State state);
    bool undo(); bool redo();
    bool canUndo() const { return cursor_>0; } bool canRedo() const { return cursor_+1<history_.size(); }
    Result generate(Mode mode, int count, double stepBeats=1, double variation=.85, double from=0, double to=-1);
    void resetGrid(); void setGlobalPitch(double semitones); void setPitch(int pad,double semitones); void setTempo(double bpm); void setPhase(double phase); void setBank(int bank); void toggleLock(int pad); void toggleReverse(int pad); void setSync(bool value); void setGate(bool value); void setPlayback(Playback mode); void setMono(bool value); void setSnap(bool value); void moveStart(int pad,double seconds); bool moveOnGrid(int pad,double seconds,double step); void setRange(int pad,double a,double b); void clearRange(int pad); bool mergePads(int keep,int other); bool splitPad(int pad,double time); bool alignPadToAttack(int pad,double maxShift=.08); bool setPadSettings(int pad,const Chop&); Result findLoops(int count,int bars,int page=0);
    void restore(State s);
private:
    Analysis a_; std::vector<State> history_{State{}}; size_t cursor_=0;
    std::vector<double> seen_; std::mt19937 rng_{0xBA501u};
};
struct Voice { bool active=false, reverse=false, releasing=false, gate=true; int note=-1; double start=0,end=0,pos=0,step=1; float gain=1,velocity=1; int age=0,releaseLeft=0; double pitchStep=1, grain=0, previous=0; int hop=0, grainAge=0; bool stretch=false; const std::vector<double>* map=nullptr; double beat=0,beatStep=0,sourceRate=0; size_t segment=0; float pan=0; int attackSamples=64, endFade=64, releaseSamples=128, stemMask=-1, choke=0; };
// Four synchronized stereo sources, ordered vocals, melody, bass, drums.
using StemLevels=std::array<float,4>;
inline constexpr StemLevels defaultStemLevels{{1.f,1.f,1.f,1.f}};
float sanitizeStemLevel(float value);
struct StemMix {std::array<const float*,4> left{},right{}; StemLevels levels=defaultStemLevels; int mask=15;};
// Independent, allocation-free native-speed source preview; never edits MIDI voices.
// 18.5 decimal MB budget, 160 kbps stereo AAC; headroom for muxing and rate-control variance.
inline int compactVideoKbps(double seconds){if(!std::isfinite(seconds)||seconds<=0||seconds>300)return 0;return std::clamp((int)std::floor(148000.0/std::max(1.,seconds)-160.),1,12000);}
inline bool sourceControlsReady(double duration,bool busy){return std::isfinite(duration)&&duration>0&&!busy;}
inline constexpr int midiPadOffset(int note,int base){return (note+128-base)%128;}
inline constexpr int midiNoteForPad(int offset,int base){return (offset+base)%128;}
inline bool playablePad(const State& s,int index){return index>=0&&index<(int)s.chops.size()&&s.chops[index].end>s.chops[index].start;}
struct SourceTransport {
 double seconds=0; bool playing=false, engaged=false;
 void clear(){seconds=0;playing=false;engaged=false;}
 void seek(double t,double duration){seconds=std::isfinite(t)?std::clamp(t,0.,std::max(0.,duration)):0.;engaged=true;}
 void toggle(double duration){if(duration<=0)return;if(seconds>=duration)seconds=0;engaged=true;playing=!playing;}
 void restart(){seconds=0;engaged=true;}
 void restartPlaying(){restart();playing=true;}
 void rewindPaused(){seconds=0;playing=false;engaged=true;}
 void yield(){playing=false;engaged=false;}
 void handleMidi(bool noteOn,bool audition){if(noteOn||audition)yield();}
 void render(const float* l,const float* r,int length,double rate,double outRate,float* ol,float* or_,int count){
  if(!playing||!l||!ol||length<=0||rate<=0||outRate<=0)return;
  double pos=seconds*rate,increment=rate/outRate;
  for(int i=0;i<count&&pos<length;++i){int a=(int)pos,b=std::min(a+1,length-1);float f=(float)(pos-a);ol[i]+=l[a]+(l[b]-l[a])*f;if(or_){auto* right=r?r:l;or_[i]+=right[a]+(right[b]-right[a])*f;}pos+=increment;}
  seconds=std::min(pos,(double)length)/rate;if(pos>=length)playing=false;
 }
};
struct PlaybackTrace {double origin=-1,position=-1;bool active=false;};
class Player {
public:
    Player();
    void reset(); void resetStemMix(){mixInitialized_=false;} void trigger(int note, float velocity, const Chop& chop, double sourceRate, double outRate, double speed, double duration=-1, Playback mode=Playback::SliceGate, bool mono=false, bool preservePitch=false, const std::vector<double>* map=nullptr, double hostBpm=0);
    void off(int note); void stopAll();
    void render(const float* left,const float* right,int sourceLength,float* outL,float* outR,int n,const StemMix* stems=nullptr,int rampSamples=480);
    double positionSeconds(double sourceRate) const;
    PlaybackTrace playbackTrace(double sr)const{if(last_<0||sr<=0)return {};const auto& v=voices_[last_];return { (v.reverse?v.end:v.start)/sr,positionSeconds(sr),v.active};}
private:
    std::array<Voice,32> voices_{}; int last_=-1;
    // Original + 4 stems. Audio thread only, shared ramp across all voices.
    std::array<float,5> mixCurrent_{{1,0,0,0,0}},mixTarget_{{1,0,0,0,0}};int mixRemaining_=0;bool mixInitialized_=false;
};
}
