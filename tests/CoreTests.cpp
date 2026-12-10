#include "Core.h"
#include "UILayout.h"
#include "BpmTitle.h"
#include <cmath>
#include <iostream>
#include <set>
#include <algorithm>
#include <stdexcept>
#define CHECK(x) do{if(!(x))throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #x);}while(0)
using namespace ba;
static std::vector<float> pulse(double bpm,double sec,int sr){std::vector<float>x((size_t)(sec*sr));for(double t=.15;t<sec-.1;t+=60/bpm){for(int j=0;j<sr*.04;++j){auto i=(size_t)(t*sr)+j;if(i<x.size())x[i]=(float)(std::sin(j*.35)*std::exp(-j/(sr*.007)));}}return x;}

static void checkVideoDisplay(){
 using namespace ba::ui;
 CHECK(videoFrameIndex(-1,17)==17);CHECK(videoFrameIndex(0,99)==0);CHECK(videoFrameIndex(1.25,0)==30);CHECK(videoFrameIndex(.5,30)==12);
 CHECK(videoFrameIndex(2.,0)==48);CHECK(videoFrameIndex(3000.,0)==7200);CHECK(videoFrameIndex(NAN,9)==9);
 CHECK((videoPreset(16./9)==std::array<int,2>{640,360}));CHECK((videoPreset(9./16)==std::array<int,2>{360,640}));CHECK((videoPreset(1)==std::array<int,2>{640,640}));
 for(int i=1;i<=5000;++i){double pos=i/29.;CHECK(videoFrameIndex(pos,0)==(int)std::floor(pos*24));CHECK(videoFrameIndex(-1,i)==i);}
 std::cout<<"PASS: video frame clock, stopped frame, reverse / jumps, capture size presets\n";
}
static void checkBpmTitles(){
 for(auto s:{"", "Untitled (1)", "audio_123", "sample", "Track 01", "2026-12-07 00-39-21", "VID_20261207", "sans titre 3", "a57c820a-8726-95e2-646d-c11401234567"})CHECK(bpmTitle(s).empty());
 CHECK(bpmTitle("Pi'erre Bourne - Kennedy")=="Pi'erre Bourne - Kennedy");CHECK(bpmTitle("  Artist__Track (Live)  ")=="Artist Track (Live)");CHECK(bpmTitle(u8"Édith Piaf - La vie en rose")==u8"Édith Piaf - La vie en rose");
 std::cout<<"PASS: manual BPM title hints, generic names rejected, version labels preserved\n";
}
static void checkLayout(){
 using namespace ba::ui;
 int cases=0;
 for(int w=680;w<=1320;w+=8)for(int h=480;h<=900;h+=5){
  auto l=layout(w,h);++cases;
  for(int i=0;i<Size;++i){auto a=l[i];CHECK(a.w>0&&a.h>0);CHECK(a.x>=0&&a.y>=0&&a.x+a.w<=w&&a.y+a.h<=h);
   for(int j=i+1;j<Size;++j){auto b=l[j];CHECK(!(a.x<b.x+b.w&&b.x<a.x+a.w&&a.y<b.y+b.h&&b.y<a.y+a.h));}}
  CHECK(l[Wave].h>=48);CHECK(l[Pad0].h>=40);CHECK(l[Video].y+l[Video].h<l[Wave].y);
 }
 std::cout<<"PASS: responsive UI geometry, "<<cases<<" window sizes\n";
}

static void checkPadRanges(){
 Analysis a;a.duration=2;a.bpm=120;Session s;s.reset(a);State state;state.chops={{.2,.4},{.8,1.}};s.restore(state);s.setRange(0,.65,.45);CHECK(s.state().chops[0].customRange);CHECK(s.state().chops[0].start==.45&&s.state().chops[0].end==.65);CHECK(s.state().chops[1].start==.8);s.toggleReverse(0);CHECK(s.state().chops[0].reverse&&s.state().chops[0].reverseSlice);CHECK(!s.state().chops[1].reverse);CHECK(s.undo()&&!s.state().chops[0].reverse);CHECK(s.redo());s.toggleLock(0);s.setRange(0,0,1);CHECK(s.state().chops[0].start==.45);s.toggleLock(0);s.clearRange(0);CHECK(!s.state().chops[0].customRange);s.setRange(0,.45,.65);
 constexpr int sr=10000;std::vector<float> source(2*sr,1.f),out(sr);Player player;auto c=s.state().chops[0];for(bool reverse:{false,true}){c.reverse=reverse;for(auto mode:{Playback::Continuous,Playback::Gate,Playback::OneShot,Playback::SliceGate}){player.reset();std::fill(out.begin(),out.end(),0.f);player.trigger(0,1,c,sr,sr,1,2,mode,true);player.render(source.data(),nullptr,(int)source.size(),out.data(),nullptr,(int)out.size());CHECK(out[1000]>.9f);CHECK(out[2500]==0);}}c.customRange=false;c.reverse=true;player.reset();std::fill(out.begin(),out.end(),0.f);player.trigger(0,1,c,sr,sr,1,2,Playback::Continuous,true);player.render(source.data(),nullptr,(int)source.size(),out.data(),nullptr,(int)out.size());CHECK(out[1000]>.9&&out[2500]==0);s.setRange(0,.5,.501);CHECK(s.state().chops[0].start==.45);std::cout<<"PASS: per-pad range, reverse bounds, lock, undo, legacy compatibility\n";
}
static void checkFreeMoves(){Analysis a;a.duration=10;a.bpm=120;Session s;s.reset(a);auto st=s.state();st.chops={{1.,2.},{4.,5.,true}};s.restore(st);CHECK(s.moveOnGrid(0,1.00123,0));CHECK(std::abs(s.state().chops[0].start-1.00123)<1e-9);CHECK(std::abs(s.state().chops[0].end-2.00123)<1e-9);CHECK(!s.moveOnGrid(1,6.,0));CHECK(!s.moveOnGrid(0,4.,0));CHECK(s.moveOnGrid(0,20.,0));CHECK(std::abs(s.state().chops[0].end-10.)<1e-9);CHECK(s.undo());CHECK(std::abs(s.state().chops[0].start-1.00123)<1e-9);std::cout<<"PASS: free pad movement, duration, boundary, lock, collision, undo\n";}
static void checkGridMoves(){
 for(bool live:{false,true}){
  Analysis a;a.duration=10;a.bpm=120;if(live){a.beats={.1,.6,1.12,1.65,2.19,2.74,3.30,3.87,4.45,5.04,5.64,6.25,6.87,7.5,8.14,8.79,9.45};}else a.phase=.1;
  Session s;s.reset(a);auto st=s.state();st.snap=false;auto t=[&](double b){return beatTime(b,st,a.beats);};st.chops={{t(2),t(4),false,true,1,3,false,true},{t(8),t(10),true}};s.restore(st);
  CHECK(s.moveOnGrid(0,t(5.17),.5));auto c=s.state().chops[0];CHECK(std::abs(beatIndex(c.start,st,a.beats)-5)<1e-7);CHECK(std::abs(beatIndex(c.end,st,a.beats)-7)<1e-7);CHECK(c.reverse&&c.reverseSlice&&c.pitch==3&&!c.customRange);CHECK(s.state().chops[1].start==t(8));CHECK(!s.moveOnGrid(1,t(9),.5));CHECK(!s.moveOnGrid(0,t(8),.5));CHECK(s.undo());CHECK(s.state().chops[0].start==t(2));CHECK(s.redo());CHECK(s.moveOnGrid(0,10,.5));c=s.state().chops[0];CHECK(c.end<=10);CHECK(std::abs(beatIndex(c.end,st,a.beats)-beatIndex(c.start,st,a.beats)-2)<1e-7);CHECK(s.moveOnGrid(0,0,.5));CHECK(s.state().chops[0].start>=0);
  constexpr int sr=10000;Player player;std::vector<float> source(10*sr,1.f),out(256);Chop initial{t(2),t(4)};player.trigger(0,1,initial,sr,sr,1,10,Playback::Continuous,true,false);player.render(source.data(),nullptr,(int)source.size(),out.data(),nullptr,256);double pos=player.positionSeconds(sr);CHECK(s.moveOnGrid(0,t(4),.5));s.setBank(1);std::fill(out.begin(),out.end(),0.f);player.render(source.data(),nullptr,(int)source.size(),out.data(),nullptr,256);CHECK(out[255]>.95f);CHECK(std::abs(player.positionSeconds(sr)-pos-256./sr)<1e-7);
 }
 std::cout<<"PASS: fixed/live grid pad moves, duration in beats, SNAP OFF, bounds, lock, collision, undo, active voice continuity\n";
}
static void checkPlayback(){
 constexpr int sr=48000;std::vector<float> src(sr*2,1.f),out(sr);Player p;Chop c{.1,.2,false,false,1};
 auto run=[&](int n){std::fill(out.begin(),out.end(),0.f);p.render(src.data(),nullptr,(int)src.size(),out.data(),nullptr,n);};
 p.trigger(60,1,c,sr,sr,1,2,Playback::Continuous,true);p.off(60);run(sr/2);CHECK(out[sr/2-1]>.95f);CHECK(std::abs(p.positionSeconds(sr)-.6)<1e-8);
 p.trigger(61,1,Chop{.8,.9,false,false,1},sr,sr,1,2,Playback::Continuous,true);run(512);CHECK(out[400]>.95&&out[400]<1.01);CHECK(p.positionSeconds(sr)>.8);p.stopAll();run(512);CHECK(out[300]==0);
 p.reset();p.trigger(60,1,c,sr,sr,1,2,Playback::Gate,true);run(sr/2);CHECK(out[sr/2-1]>.95);p.off(60);run(512);CHECK(out[300]==0);
 p.reset();p.trigger(60,1,c,sr,sr,1,2,Playback::OneShot,true);p.off(60);run(sr/2);CHECK(out[1000]>.95&&out[sr/4]==0);
 p.reset();p.trigger(60,1,c,sr,sr,1,2,Playback::SliceGate,true);p.off(60);run(512);CHECK(out[300]==0);
 p.reset();p.trigger(60,1,c,sr,sr,1,2,Playback::Continuous,false);p.trigger(61,1,c,sr,sr,1,2,Playback::Continuous,false);run(512);CHECK(out[300]>1.95);
 p.reset();c.reverse=true;p.trigger(60,1,c,sr,sr,1,2,Playback::Continuous,true);run(7200);CHECK(out[7100]>.95&&p.positionSeconds(sr)<.06);run(7200);CHECK(out[7000]==0);
 p.reset();c.reverse=false;p.trigger(60,1,c,sr,sr,2,2,Playback::Continuous,true);run(12000);CHECK(std::abs(p.positionSeconds(sr)-.6)<1e-8);
 p.reset();c={1.9,1.99,false,false,1};p.trigger(60,1,c,sr,sr,1,2,Playback::Continuous,true);run(12000);CHECK(out[11000]==0);
 std::cout<<"PASS: continuous / gate / one shot / slice gate / mono / poly / reverse / stop / source clock\n";
}
static void checkGrid(){
 Session s;auto a=analyse(pulse(140,180,12000),12000);s.reset(a);CHECK(s.state().playback==Playback::Continuous&&s.state().mono);CHECK(std::abs(a.bpm-140)<.1);s.setTempo(140);s.setPhase(.15);auto r=s.generate(Mode::Find,32,.5);CHECK(r.changed==32);auto first=s.state();for(auto c:first.chops)CHECK(std::abs(c.start-snapTime(c.start,140,.15,.5))<1e-6);
 s.generate(Mode::Find,32,.5);for(auto c:s.state().chops)for(auto old:first.chops)CHECK(std::abs(c.start-old.start)>.01);s.setPlayback(Playback::Gate);s.setMono(false);s.setSnap(false);CHECK(s.undo()&&s.state().snap);CHECK(s.undo()&&s.state().mono);CHECK(s.undo()&&s.state().playback==Playback::Continuous);CHECK(s.redo()&&s.state().playback==Playback::Gate);double dest=snapTime(5.37,140,.15,.5);s.moveStart(0,dest);CHECK(std::abs(s.state().chops[0].start-dest)<1e-8);s.toggleLock(0);s.moveStart(0,10);CHECK(s.state().chops[0].start==dest);
 s.setTempo(280);CHECK(std::abs(snapTime(.15+60./280,280,.15,1)-(.15+60./280))<1e-8);
 std::cout<<"PASS: beat grid, snap, phase, tempo refinement, fresh cuts, manual moves, history\n";
}
static void checkStrictGrid(){
 Analysis a; a.duration=48; a.bpm=93.7; a.phase=.137;
 // Deliberately off-grid attacks, including close pairs and edges.
 for(int i=0;i<180;++i)a.peaks.push_back({.009+i*.259, .3+(i%7)*.1});
 int runs=0;
 for(auto m:{Mode::Find,Mode::Slicer,Mode::Random,Mode::Transient})
 for(double bpm:{75.,93.7,140.,280.})for(double phase:{-.21,.137,.82})
 for(double step:{.0625,.125,.25,.5,1.,2.,4.,8.,16.}){
  Session s;s.reset(a);s.setTempo(bpm);s.setPhase(phase);s.setSnap(false);
  for(int n=0;n<3;++n){s.generate(m,64,step,.85,.214,45.781);++runs;
   for(auto c:s.state().chops){if(c.end<=c.start)continue;
    CHECK(c.start>=.214&&c.end<=45.781);
    CHECK(std::abs(c.start-snapTime(c.start,bpm,phase,step))<1e-8);
   }
  }
 }
 Session s;s.reset(a);s.generate(Mode::Transient,16,1);CHECK(!s.state().chops.empty());
 double original=s.state().chops[0].start;s.moveStart(0,original+.031);s.toggleLock(0);auto before=s.state();
 auto r=s.generate(Mode::Find,16,1);CHECK(r.changed==0&&r.message.find("Unlock")!=std::string::npos);CHECK(s.state().chops[0].start==before.chops[0].start);
 s.toggleLock(0);s.generate(Mode::Find,16,1);for(auto c:s.state().chops)CHECK(std::abs(c.start-snapTime(c.start,a.bpm,a.phase,1))<1e-8);
 std::cout<<"PASS: strict grid, all 4 modes, SNAP OFF, off-grid attacks, bounds, locked cue protection: "<<runs<<" generations\n";
}
static void checkPitch(){
 constexpr int sr=48000;std::vector<float> x(sr*8),o(sr*2),split(sr*2);for(int i=0;i<(int)x.size();++i)x[i]=(float)std::sin(i*2*3.141592653589793*440/sr);
 int cases=0;for(double speed:{.5,.75,1.,1.5,2.})for(double pitch:{-12.,0.,7.,12.})for(bool reverse:{false,true}){Player p,q;Chop c{1.,7.,false,reverse,1.f,pitch};std::fill(o.begin(),o.end(),0.f);std::fill(split.begin(),split.end(),0.f);p.trigger(60,1,c,sr,sr,speed,8,Playback::Continuous,true,true);q.trigger(60,1,c,sr,sr,speed,8,Playback::Continuous,true,true);p.render(x.data(),x.data(),(int)x.size(),o.data(),nullptr,(int)o.size());for(int i=0;i<(int)split.size();i+=257)q.render(x.data(),x.data(),(int)x.size(),split.data()+i,nullptr,std::min(257,(int)split.size()-i));CHECK(o==split);int n=0;for(int i=sr/2+1;i<sr*3/2;++i)if(o[i-1]<=0&&o[i]>0)++n;double expected=440*std::pow(2.,pitch/12.);CHECK(std::abs(n-expected)<expected*.025);double clock=reverse?7.-1./sr-speed*2:1.+speed*2;CHECK(std::abs(p.positionSeconds(sr)-clock)<1e-7);++cases;}
 Session s;s.reset(Analysis{10,120,0,1,{}});s.generate(Mode::Slicer,4);s.setPitch(0,7);CHECK(s.state().chops[0].pitch==7);CHECK(s.state().chops[1].pitch==0);CHECK(s.undo()&&s.state().chops[0].pitch==0);CHECK(s.redo()&&s.state().chops[0].pitch==7);s.setPitch(0,99);CHECK(s.state().chops[0].pitch==24);auto saved=s.state();s.restore(saved);CHECK(s.state().chops[0].pitch==24);
 std::cout<<"PASS: independent pitch, source clock, reverse, block invariance, pad pitch history: "<<cases<<" cases\n";
}
static void checkMusicalGrid(){
 constexpr int sr=12000;double worst=0;
 for(double bpm:{75.,93.7,120.,140.,175.}){double period=60/bpm,phase=.173;std::vector<float>x(sr*90);
  auto hit=[&](double t,double f,double amp,double decay){int k=(int)std::round(t*sr);for(int j=0;j<sr*.09&&k+j<(int)x.size();j++)x[k+j]+=(float)(amp*std::sin(2*3.141592653589793*f*j/sr)*std::exp(-j/(sr*decay)));};
  int n=0;for(double t=phase;t<89.5;t+=period,++n){hit(t,65,n%4==0?.95:.65,.04);hit(t+period*.5,3600,.75,.007);if(n%2==0)hit(t+.018,750,.28,.025);if(n%4==2)hit(t+period*.25,1300,.38,.035);}
  auto a=analyse(x,sr,true,true,true);CHECK(std::abs(a.bpm-bpm)<.02);CHECK(std::abs(std::remainder(a.phase-phase,period))<.008);Session s;s.reset(a);
  for(int pass=0;pass<4;++pass){auto result=s.generate(Mode::Find,32,1,.65);CHECK(s.state().chops.size()==32);CHECK(result.changed>0);
   for(auto c:s.state().chops){CHECK(std::abs(c.start-snapTime(c.start,a.bpm,a.phase,1))<1e-8);double err=std::abs(std::remainder(c.start-phase,period));worst=std::max(worst,err);CHECK(err<.008);}}
  std::cout<<"MIXED "<<bpm<<" -> "<<a.bpm<<" phase "<<a.phase<<"\n";
 }
 // Sparse track: only musically eligible grid points should be proposed, even after repeated clicks.
 Analysis a; a.duration=40;a.bpm=120;a.phase=.15;a.peaks={{.15,1,.5,0,0},{4.15,.8,0,.5,0},{9.15,.6,0,0,.5}};Session s;s.reset(a);
 for(int i=0;i<8;++i){s.generate(Mode::Find,32,1);CHECK(s.state().chops.size()==3);for(auto c:s.state().chops)CHECK(std::any_of(a.peaks.begin(),a.peaks.end(),[&](auto p){return std::abs(c.start-p.time)<1e-8;}));}
 std::cout<<"PASS: multiband kick / offbeat / melodic-onset grid, worst error "<<worst*1000<<" ms; sparse-track selection\n";
}

static void checkAdaptiveAndGlobalPitch(){
 constexpr int sr=12000; double worst=0;int tracked=0;
 for(int kind=0;kind<5;++kind){std::vector<float>x(sr*100);std::vector<double>truth;double t=2.317;
  for(int k=0;t<98;++k){double bpm=kind==0?100+5*std::sin(k*.05):kind==1?94+12.*k/170:kind==2?120+3*std::sin(k*.1):kind==3?105+((k/32)%2?3:-3):100;double period=60/bpm;truth.push_back(t);
   auto hit=[&](double pos,double freq,double gain,double decay){int n=(int)std::round(pos*sr);for(int j=0;j<sr*.07&&n+j<(int)x.size();++j)x[n+j]+=(float)(gain*std::sin(6.283185307179586*freq*j/sr)*std::exp(-j/(sr*decay)));};
   hit(t,65,k%4==0?.9:.6,.025);hit(t+period*.5,3500,.7,.005);if(k%2)hit(t+.022,780,.3,.02);t+=period;
  }
  auto a=analyse(x,sr,true,true,true);CHECK(std::abs(a.leadIn-2.317)<.004);CHECK((kind<4)==(a.beats.size()>1));tracked+=a.beats.size()>1;Session s;s.reset(a);
  for(Mode mode:{Mode::Find,Mode::Slicer,Mode::Random,Mode::Transient}){s.generate(mode,128,1);CHECK(s.state().chops.size()>=100);for(auto c:s.state().chops){if(c.end<=c.start)continue;CHECK(c.start>=a.leadIn-.025);CHECK(std::abs(c.start-snapGrid(c.start,s.state(),a.beats,1))<1e-7);if(mode==Mode::Find){double d=1e9;for(double q:truth)d=std::min(d,std::abs(q-c.start));worst=std::max(worst,d);CHECK(d<.008);}}}
  s.setTempo(120);CHECK(!s.state().adaptive);s.resetGrid();CHECK(s.state().adaptive==(kind<4));
 }
 // Nonuniform source beats become equal host beats, in both directions and across block boundaries.
 std::vector<double> map{.2,.7,1.24,1.71,2.26,2.75,3.27,3.81,4.3,4.85,5.34,5.87,6.35}; State st;st.adaptive=true;
 for(double b=-1.5;b<14;b+=.125)CHECK(std::abs(beatIndex(beatTime(b,st,map),st,map)-b)<1e-9);
 std::vector<float>x(sr*7),out(sr*2);for(int i=0;i<(int)x.size();++i)x[i]=(float)std::sin(6.283185307179586*440*i/sr);
 Session s;s.reset(Analysis{7,120,0,1,{}});s.generate(Mode::Slicer,4);s.setGlobalPitch(5);s.setPitch(0,7);CHECK(effectivePitch(s.state(),s.state().chops[0])==12);CHECK(effectivePitch(s.state(),s.state().chops[1])==5);CHECK(s.undo()&&effectivePitch(s.state(),s.state().chops[0])==5);CHECK(s.redo());auto saved=s.state();s.restore(saved);CHECK(s.state().globalPitch==5);s.setGlobalPitch(24);CHECK(effectivePitch(s.state(),s.state().chops[0])==24);
 for(bool rev:{false,true})for(double host:{90.,120.,150.})for(double p:{-12.,0.,12.}){Player player;Chop c{map[4],map[8]+1./sr,false,rev,1,p};player.trigger(60,1,c,sr,sr,host/120.,7,Playback::Continuous,true,true,&map,host);double first=beatIndex(rev?map[8]:map[4],st,map);int n=(int)std::round(sr*60/host);for(int k=0;k<3;++k){std::fill(out.begin(),out.end(),0.f);for(int i=0;i<n;i+=257)player.render(x.data(),x.data(),(int)x.size(),out.data()+i,nullptr,std::min(257,n-i));double target=beatTime(first+(rev?-1:1)*(k+1)*n*host/(60*sr),st,map);CHECK(std::abs(player.positionSeconds(sr)-target)<1e-7);if(k==1){int crossings=0;for(int i=300;i<n-300;++i)if(out[i-1]<=0&&out[i]>0)++crossings;double measured=double(crossings)*sr/(n-600);CHECK(std::abs(measured-440*std::pow(2.,p/12.))<440*std::pow(2.,p/12.)*.04);}}}
 std::cout<<"PASS: adaptive beat map ("<<tracked<<" variable tracks), leading silence, all 4 cut modes, worst Find onset error "<<worst*1000<<" ms; warp clock and global/pad pitch\n";
}

static void checkHQ(){constexpr int sr=48000;constexpr double pi=3.141592653589793;for(int f:{2000,18000}){std::vector<float>x(sr*2),r(sr*2),l(sr/2),out(sr/2);for(int i=0;i<(int)x.size();++i){x[i]=std::sin(2*pi*f*i/sr);r[i]=-x[i];}ba::Player p;p.trigger(60,1,{.1,1.9,false,false,1,0},sr,sr,2,2,ba::Playback::Continuous,true,false);p.render(x.data(),r.data(),x.size(),l.data(),out.data(),l.size());double power=0,err=0;for(int i=256;i<(int)l.size();++i){power+=l[i]*l[i];err=std::max(err,(double)std::abs(l[i]+out[i]));}double rms=std::sqrt(power/(l.size()-256));std::cout<<f<<" Hz speed x2: RMS "<<rms<<", stereo error "<<err<<'\n';CHECK(err<=1e-6);CHECK(f==2000?rms>=.6:rms<=.04);}}

static void checkStemMixer(){
 constexpr int sr=48000,len=sr*2;std::vector<float> original(len,.91f),originalR(len,-.91f);std::array<std::vector<float>,4> l,r;StemMix mix;for(int k=0;k<4;++k){l[k].assign(len,.1f*(k+1));r[k].assign(len,-.1f*(k+1));mix.left[k]=l[k].data();mix.right[k]=r[k].data();}
 auto render=[&](Player& p,int n,const StemMix* m){std::vector<float> a(n),b(n);p.render(original.data(),originalR.data(),len,a.data(),b.data(),n,m,480);for(int i=0;i<n;++i)CHECK(std::abs(a[i]+b[i])<1e-6);return a;};
 auto start=[&](Player& p,bool reverse=false,double pitch=0){p.trigger(60,1,{.1,1.8,false,reverse,1,pitch},sr,sr,1,2,Playback::SliceGate,true,true);};
 Player p;start(p);CHECK(std::abs(render(p,512,&mix).back()-.91)<1e-6);double before=p.positionSeconds(sr);mix.levels={.5f,1.f,0.f,1.5f};auto a=render(p,480,&mix);CHECK(std::abs(a.front()-(.91+(.85-.91)/480))<1e-6);CHECK(std::abs(a.back()-.85)<1e-6);CHECK(std::abs(p.positionSeconds(sr)-before-.01)<1e-8);
 mix.mask=1;CHECK(std::abs(render(p,512,&mix).back()-.05)<1e-6);mix.mask=0;CHECK(std::abs(render(p,512,&mix).back())<1e-7);mix.mask=15;mix.levels=defaultStemLevels;CHECK(std::abs(render(p,512,&mix).back()-.91)<1e-6);
 for(bool rev:{false,true})for(double pitch:{0.,12.,-12.}){Player a,b;start(a,rev,pitch);start(b,rev,pitch);mix.levels=defaultStemLevels;render(a,1024,&mix);render(b,1024,&mix);mix.levels={0,.25f,1.f,.5f};auto one=render(a,960,&mix);std::vector<float> parts;for(int n:{17,91,1,401,450}){auto part=render(b,n,&mix);parts.insert(parts.end(),part.begin(),part.end());}CHECK(one.size()==parts.size());for(size_t i=0;i<one.size();++i)CHECK(std::abs(one[i]-parts[i])<2e-6);CHECK(std::abs(a.positionSeconds(sr)-b.positionSeconds(sr))<1e-9);CHECK(std::abs(one.back()-.55)<1e-5);}
 Player restored;mix.mask=4;mix.levels={1,1,.5f,1};start(restored);CHECK(std::abs(render(restored,512,&mix).back()-.15)<1e-6);restored.reset();restored.resetStemMix();mix.mask=0;start(restored);auto muted=render(restored,512,&mix);for(float x:muted)CHECK(x==0);CHECK(sanitizeStemLevel(-1)==0);CHECK(sanitizeStemLevel(9)==1.5f);CHECK(sanitizeStemLevel(std::nanf(""))==1.f);
 std::cout<<"PASS: live stem gain, mute/solo, exact unity bypass, stereo, 10 ms smoothing, restore initialization, reverse and pitch, block invariance\n";
}

static void checkExtendedTempo(){for(double bpm:{52.,55.,60.,64.,75.,81.,95.,100.,120.,140.,160.,190.,198.,205.,209.}){int sr=12000;std::vector<float>x(sr*35);auto hit=[&](double t,double f,double amp,double decay){int k=int(std::round(t*sr));for(int j=0;j<sr*.08&&k+j<(int)x.size();j++)x[k+j]+=(float)(amp*std::sin(6.283185307179586*f*j/sr)*std::exp(-j/(sr*decay)));};int i=0;for(double t=.21;t<34.5;t+=60/bpm,++i){hit(t,60,.65+(i%4==0?.3:0),.035);hit(t+30/bpm,3500,.8,.007);if(i%2==1)hit(t,900,.3,.02);}auto a=ba::analyse(x,sr),b=ba::analyse(x,sr,false);CHECK(std::abs(a.bpm-bpm)<.08);std::cout<<"TEMPO "<<bpm<<" modern "<<a.bpm<<" legacy "<<b.bpm<<"\n";}}
static void checkTempoConsensus(){const int sr=12000; for(double bpm:{112.,127.,140.,156.,170.,178.})for(int kind=0;kind<8;kind++){std::vector<float>x(sr*28);std::mt19937 rng(123+kind);std::uniform_real_distribution<double> u(0,1);auto hit=[&](double t,double f,double amp,double decay){int k=std::round(t*sr);if(k<0)return;for(int j=0;j<sr*.12&&k+j<(int)x.size();j++)x[k+j]+=amp*std::sin(6.2831853*f*j/sr)*std::exp(-j/(sr*decay));};double p=60/bpm;int i=0;for(double t=.3;t<27.7;t+=p,++i){if(kind!=3||i%4==0||i%4==3)hit(t,65,i%4==0?.9:.5,.032);if(i%2==1)hit(t,1000,.7,.021);if(kind!=5)hit(t+p*(kind==2?.64:.5),3500,.8,.007);if(kind==1||kind==2||kind==3||kind==4){if(i%4==0)hit(t+.25*p,1700,.95,.013);if(i%4==1)hit(t+.75*p,2700,.8,.012);if(i%4==2)hit(t+.5*p,95,.7,.025);}if(kind==4||kind==6){for(int k=0;k<4;k++)if(u(rng)>.25)hit(t+p*k/4.,2400,.5+u(rng)*.6,.008);}if(kind==7){hit(t+p*.91,2300,1.6,.011);hit(t+p*.12,2200,1.3,.01);}}
if(kind==5||kind==6||kind==7){for(double t=.6;t<(kind==5?9:12);t+=60/(bpm*1.09))hit(t,kind==5?75:2600,kind==5?1.4:1.7,.018);}
auto old=analyse(x,sr,true,false),a=analyse(x,sr,true,true,true,true);CHECK(std::abs(a.bpm-bpm)<.08);CHECK(a.beats.empty());std::cout<<bpm<<" "<<kind<<" "<<old.bpm<<" -> "<<a.bpm<<" c="<<a.confidence<<"\n";}}

static void checkLiveDrift(){const int sr=12000;for(int kind=0;kind<7;++kind){std::vector<float>x(sr*90);std::vector<double>truth;auto hit=[&](double t,double f,double amp,double decay){int k=std::round(t*sr);if(k<0)return;for(int j=0;j<sr*.09&&k+j<(int)x.size();j++)x[k+j]+=amp*std::sin(6.2831853*f*j/sr)*std::exp(-j/(sr*decay));};std::mt19937 rng(123);std::uniform_real_distribution<double> u(-1,1);double t=.45;for(int k=0;t<89;++k){double bpm=kind==0?85+30*t/89:kind==1?110+18*std::sin(t*.12):kind==2?100+((k/24)%2?10:-10):kind==3?156+10*std::sin(t*.2):kind==4?100+12*std::sin(t*.12):kind==5?100+8*std::sin(t*.12):100;double p=60/bpm;truth.push_back(t);if(kind!=4||k%12!=7)hit(t,65,k%4==0?1:.7,.035);if(k%2)hit(t+.012,900,.55,.021);hit(t+p*.63,3500,.65,.008);if(kind==5)hit(t+p*.24,1800,.8,.013);t+=p*(1+(kind==6?.0:.018*u(rng)));}auto a=ba::analyse(x,sr,true,true,true,true);std::vector<double>errors;for(double q:truth){double d=1e3;for(double b:a.beats)d=std::min(d,std::abs(b-q));errors.push_back(d);}std::sort(errors.begin(),errors.end());if(kind==6){CHECK(a.beats.empty());CHECK(std::abs(a.bpm-100)<.1);}else{CHECK(a.beats.size()>1);CHECK(std::abs(double(a.beats.size())/truth.size()-1)<.05);CHECK(errors[errors.size()*9/10]<.008);CHECK(errors.back()<.065);Session session;session.reset(a);session.generate(Mode::Find,32,1);for(auto c:session.state().chops)CHECK(std::abs(c.start-snapGrid(c.start,session.state(),a.beats,1))<1e-7);}std::cout<<kind<<" bpm "<<a.bpm<<" map "<<a.beats.size()<<" / "<<truth.size()<<" p90 "<<errors[errors.size()*9/10]<<" max "<<errors.back()<<"\n";}}

static void checkTerminalTitle(){
 using namespace ba::ui;int previous=0;std::uint64_t end=titleDuration();CHECK(end>=1200&&end<=2400);
 CHECK(terminalTitleFrame(0).characters==0);
 for(std::uint64_t ms=0;ms<end+8500;++ms){auto f=terminalTitleFrame(ms);CHECK(f.characters>=previous&&f.characters<=int(terminalTitle.size()));if(ms<end){CHECK(f.characters<int(terminalTitle.size()));CHECK(f.cursor);}else{CHECK(f.characters==int(terminalTitle.size()));CHECK(f.cursor==(((ms-end)/425)%2==0));}previous=f.characters;}
 std::uint64_t at=0;int n=0;for(int delay:titleKeyTimes){at+=delay;CHECK(terminalTitleFrame(at-1).characters==n);CHECK(terminalTitleFrame(at).characters==++n);}
 CHECK(terminalTitleFrame(24ull*60*60*1000).characters==20);std::cout<<"PASS: terminal title typing, 20 key boundaries, blink, no repeat, "<<end<<" ms\n";
}
static void checkOnlineAndReferences(){
 for(const auto& u:{"https://www.youtube.com/watch?v=abcdefghijk","https://youtu.be/abcdefghijk?t=15","https://www.youtube.com/shorts/abcdefghijk?x=1","https://m.youtube.com/watch?v=abcdefghijk&list=123"})CHECK(youtubeVideoId(u)=="abcdefghijk");
 for(const auto& u:{"https://youtube.com.evil/watch?v=abcdefghijk","https://www.youtube.com@evil.test/watch?v=abcdefghijk","http://youtu.be/abcdefghijk","https://youtu.be/abc","https://youtu.be/abcdefghijk/other","https://youtu.be/abcd;fghijk","https://www.youtube.com/playlist?list=abc","--exec=whatever"})CHECK(youtubeVideoId(u).empty());
 constexpr int sr=12000;for(double b:{127.,156.}){auto a=analyse(pulse(b,30,sr),sr,true,true,true);CHECK(std::abs(a.bpm-b)<.08);auto good=verifyTempoReference(a,b);CHECK(good.accepted);CHECK(!verifyTempoReference(a,b+7).accepted);CHECK(!verifyTempoReference(a,b-7).accepted);a.beats={.2,.7,1.21};CHECK(!verifyTempoReference(a,b).accepted);}
 std::cout<<"PASS: strict YouTube URL parsing, 127/156 BPM reference verification, wrong tempo rejection and live grid protection\n";
}
static void checkPlaybackDisplay(){
 using namespace ba::ui;std::set<std::uint32_t> colours;for(int i=0;i<16;++i)colours.insert(padColourValue(i));CHECK(colours.size()==16);for(int page=0;page<64;++page){colours.clear();for(int i=0;i<16;++i)colours.insert(padColourValue(page*16+i));CHECK(colours.size()==16);}
 CHECK((playedRange(3,1,5)==std::array<double,2>{1,3}));CHECK((playedRange(1,9,5)==std::array<double,2>{1,5}));
 const int sr=1000;std::vector<float> src(6000,.5f),out(2000);Player p;Chop c{1,1.5};CHECK(p.playbackTrace(sr).position<0);
 p.trigger(1,1,c,sr,sr,1,6,Playback::Continuous,true);p.render(src.data(),src.data(),6000,out.data(),nullptr,1000);auto t=p.playbackTrace(sr);CHECK(t.active&&t.origin==1&&std::abs(t.position-2)<.001);
 p.trigger(2,1,Chop{3,3.5},sr,sr,1,6,Playback::Gate,true);p.render(src.data(),src.data(),6000,out.data(),nullptr,250);t=p.playbackTrace(sr);CHECK(t.active&&t.origin==3&&std::abs(t.position-3.25)<.001);p.off(2);p.render(src.data(),src.data(),6000,out.data(),nullptr,256);t=p.playbackTrace(sr);CHECK(!t.active&&t.position>3.25&&t.position<3.4);
 p.trigger(3,1,c,sr,sr,1,6,Playback::OneShot,true);p.render(src.data(),src.data(),6000,out.data(),nullptr,700);t=p.playbackTrace(sr);CHECK(!t.active&&std::abs(t.position-1.5)<.001);c.reverse=true;p.trigger(4,1,c,sr,sr,1,6,Playback::OneShot,true);p.render(src.data(),src.data(),6000,out.data(),nullptr,200);t=p.playbackTrace(sr);CHECK(t.active&&t.origin==1.5&&t.position<1.5);p.reset();CHECK(p.playbackTrace(sr).position<0);
 std::cout<<"PASS: pad colours on 64 pages, actual MIDI source trace, continuous / gate / one shot / reverse\n";
}
static void checkDirectReferenceApply(){
 Analysis a;a.duration=12;a.bpm=135;a.phase=.15;a.beats={.15,.60,1.08,1.57};Session s;s.reset(a);auto st=s.state();st.chops={{1.,2.},{4.,5.}};s.restore(st);auto before=s.state();s.setTempo(161.);CHECK(s.state().bpm==161.);CHECK(!s.state().adaptive);CHECK(s.state().phase==before.phase);CHECK(s.state().chops.size()==2);CHECK(s.state().chops[0].start==1.&&s.state().chops[0].end==2.);CHECK(s.state().chops[1].start==4.&&s.state().chops[1].end==5.);CHECK(s.undo());CHECK(s.state().bpm==before.bpm);CHECK(s.state().adaptive==before.adaptive);CHECK(s.redo());CHECK(s.state().bpm==161.);std::cout<<"PASS: direct reference BPM 161, existing chops and phase preserved, undo/redo\n";
}
static void checkSourceTransport(){
 State padState;padState.chops={{0,1},{1,1},{2,3}};CHECK(playablePad(padState,0));CHECK(!playablePad(padState,1));CHECK(playablePad(padState,2));CHECK(!playablePad(padState,-1));CHECK(!playablePad(padState,3));
 // Rewind is deliberately paused, regardless of previous preview state.
 for(bool wasPlaying:{false,true}){SourceTransport t;t.seek(.5,2);if(wasPlaying)t.toggle(2);float src[]={1,2,3,4,5,6,7,8};for(int i=0;i<100;++i){t.rewindPaused();CHECK(t.engaged&&!t.playing&&t.seconds==0);float silent[4]={};t.render(src,src,8,4,4,silent,nullptr,4);CHECK(silent[0]==0&&t.seconds==0);t.toggle(2);float audible[4]={};t.render(src,src,8,4,4,audible,nullptr,4);CHECK(audible[0]==1&&audible[3]==4&&t.seconds==1&&t.playing);t.handleMidi(true,false);CHECK(!t.engaged&&!t.playing);t.toggle(2);CHECK(t.playing);}}
 std::cout<<"PASS: 200 rewind / Play Sample cycles, silence while paused, audio from zero, MIDI handoff\n";
 SourceTransport restartPreview;restartPreview.seek(1,3);restartPreview.restartPlaying();CHECK(restartPreview.playing&&restartPreview.engaged&&restartPreview.seconds==0);restartPreview.handleMidi(false,false);CHECK(restartPreview.playing);restartPreview.handleMidi(true,false);CHECK(!restartPreview.playing&&!restartPreview.engaged);
 Player mouse;Chop slice{0,.02};std::vector<float> srcMouse(4000,1.f),outMouse(4000);mouse.trigger(128,1,slice,48000,48000,1,4000./48000,Playback::OneShot,false);mouse.off(0);mouse.render(srcMouse.data(),srcMouse.data(),4000,outMouse.data(),nullptr,4000);CHECK(outMouse[400]>.1f);CHECK(std::abs(outMouse[1200])<1e-6f);CHECK(!mouse.playbackTrace(48000).active);

 CHECK(sourceControlsReady(180,false));CHECK(!sourceControlsReady(180,true));CHECK(!sourceControlsReady(0,false));CHECK(!sourceControlsReady(NAN,false));
 SourceTransport independent;independent.toggle(180);for(int i=0;i<100;++i){independent.handleMidi(false,false);CHECK(independent.engaged&&independent.playing);}independent.handleMidi(true,false);CHECK(!independent.engaged&&!independent.playing);independent.toggle(180);independent.handleMidi(false,true);CHECK(!independent.engaged&&!independent.playing);std::cout<<"PASS: preview availability independent of host transport, MIDI/audition priority\n";
 CHECK(compactVideoKbps(180)==662);CHECK(compactVideoKbps(300)==333);CHECK(compactVideoKbps(0)==0);CHECK(compactVideoKbps(301)==0);for(int d=1;d<=300;++d)CHECK((compactVideoKbps(d)+160.)*1000*d/8<=18500000.);
 SourceTransport p;float src[]={0,1,2,3,4,5,6,7},out[8]={};p.seek(0.25,2);p.toggle(2);p.render(src,src,8,4,8,out,nullptr,4);CHECK(std::abs(p.seconds-.75)<1e-9);CHECK(out[0]==1&&out[1]==1.5f&&out[3]==2.5f);p.toggle(2);p.render(src,src,8,4,8,out,nullptr,4);CHECK(p.seconds==.75);p.restart();CHECK(p.seconds==0&&!p.playing);p.toggle(2);p.seek(1.75,2);p.render(src,src,8,4,8,out,nullptr,4);CHECK(!p.playing&&p.seconds==2);p.toggle(2);CHECK(p.playing&&p.seconds==0);p.yield();CHECK(!p.engaged&&!p.playing);p.clear();CHECK(p.seconds==0);std::cout<<"PASS: source preview play/pause/restart/seek, fractional rate, end, MIDI handoff\n";
}
static void checkAdaptiveV5(){
 const int sr=12000;
 for(int kind:{0,1,2,3,4,7}){std::vector<float> x(sr*60);std::vector<double> truth;
  auto hit=[&](double t,double f,double amp,double decay){int k=int(t*sr);for(int j=0;j<sr*.08&&k+j<(int)x.size();++j)if(k+j>=0)x[k+j]+=float(amp*std::sin(6.283185307*f*j/sr)*std::exp(-j/(sr*decay)));};
  for(double t=.5,k=0;t<59;++k){double bpm=kind==0?88+12*std::sin(t*.2):kind==1?95+20*t/59:kind==2?88+18*std::sin(t*.11):kind==3?105:kind==4?92+10*std::sin(t*.11):98;double p=60/bpm;truth.push_back(t);double amp=kind==2&&t>=20?.28:1.;int i=int(k);if(kind!=4||i%13!=8){if(i%2==0)hit(t,65,.75*amp,.035);else hit(t,900,.8*amp,.02);}if(kind==7)hit(t+p*.5,3500,.6,.009);t+=p;}
  auto v4=analyse(x,sr,true,true,true),v5=analyse(x,sr,true,true,true,true);
  auto matches=[&](const Analysis& a){int count=0;for(double t:truth){double d=1e3;if(a.beats.empty())d=std::abs(std::remainder(t-a.phase,60/a.bpm));else for(double q:a.beats)d=std::min(d,std::abs(q-t));if(d<.045)++count;}return count;};
  CHECK(matches(v5)>=int(truth.size()*.95));CHECK(matches(v5)>=matches(v4));if(kind==3||kind==7)CHECK(v5.beats.empty());else CHECK(v5.beats.size()>1);
  std::cout<<"V5 fixture "<<kind<<": "<<matches(v4)<<" -> "<<matches(v5)<<" / "<<truth.size()<<" beats within 45ms\n";
 }
}

static void checkFindRhythmicPhase(){
 for(bool adaptive:{false,true}){
  Analysis a; a.bpm=120; a.phase=.12; double t=a.phase;
  for(int k=0;k<160;++k){if(adaptive)a.beats.push_back(t);a.peaks.push_back({t,k%4==2?1.:.45,k%4==2?1.:.25,0,0});t+=adaptive?.5+.035*std::sin(k*.2):.5;}
  a.duration=t-.22; Session s;s.reset(a);
  for(int pass=0;pass<8;++pass){auto r=s.generate(Mode::Find,16,1,1.);CHECK(s.state().chops.size()==16);for(auto c:s.state().chops){double b=beatIndex(c.start,s.state(),a.beats);CHECK(std::llround(b)%4==2);CHECK(std::abs(beatIndex(c.end,s.state(),a.beats)-b-1)<1e-8);CHECK(c.end<=a.duration);}}
  s.generate(Mode::Find,16,1,1.,a.duration-.1,a.duration); // no full slice fits; retain previous state
  CHECK(s.state().chops.size()==16);
 }
 std::cout<<"PASS: FIND common rhythmic phase, fixed/adaptive maps, full slices, variation and region bounds\n";
}
constexpr bool checkMidiMapping(){for(int base: {0,60})for(int i=0;i<128;++i)if(ba::midiPadOffset(ba::midiNoteForPad(i,base),base)!=i)return false;return ba::midiPadOffset(60,60)==0&&ba::midiPadOffset(75,60)==15&&ba::midiPadOffset(0,0)==0;}
static_assert(checkMidiMapping(),"MIDI mapping round trip");
static void checkAttackAlignedV7(){
 for(double bpm:{55.,70.5,75.,94.,120.,141.,156.,198.}){auto a=analyse(pulse(bpm,32,12000),12000,true,true,true,true,true,true);CHECK(a.attackAligned);CHECK(std::abs(a.bpm-bpm)<.15);CHECK(a.confidence>0);}

 for(bool adaptive:{false,true}){
  Analysis a; a.bpm=120; a.phase=.2;a.confidence=.8;a.attackAligned=true;
  double t=a.phase;for(int k=0;k<80;++k){if(adaptive)a.beats.push_back(t);double offset=k%4==0?.018:.080;a.peaks.push_back({t+offset,1.,.8,.2,0});t+=adaptive?.5+.025*std::sin(k*.2):.5;}a.duration=t;
  Session s;s.reset(a);auto r=s.generate(Mode::Find,16,1);CHECK(r.changed==16);
  for(auto c:s.state().chops){CHECK(std::any_of(a.peaks.begin(),a.peaks.end(),[&](auto p){return std::abs(p.time-c.start)<1e-8;}));double b=beatIndex(c.start,s.state(),a.beats);CHECK(std::llround(b)%4==0);CHECK(std::abs(beatIndex(c.end,s.state(),a.beats)-b-1)<1e-8);CHECK(c.end<=a.duration);}
  s.toggleLock(0);auto locked=s.state().chops[0];s.generate(Mode::Find,16,1);CHECK(s.state().chops[0].start==locked.start);CHECK(s.state().chops[0].end==locked.end);
 }
 Analysis uncertain;uncertain.duration=10;uncertain.attackAligned=true;uncertain.peaks={{.2,1,.8,0,0}};Session s;s.reset(uncertain);CHECK(s.generate(Mode::Find,16,1).exhausted);CHECK(s.state().chops.empty());s.setTempo(120);CHECK(s.state().manualGrid);s.resetGrid();CHECK(!s.state().manualGrid);
 std::cout<<"PASS: V7 onset alignment, rejection of 80ms off-grid attacks, exact musical duration, locked pads and unknown tempo guard\n";
}
static void checkSmartRounding61(){Analysis a;a.bpm=139.83;a.confidence=.8;for(int i=0;i<40;++i)a.beats.push_back(i*60./a.bpm);CHECK(roundedTempo(a)==140.);a.confidence=.14;CHECK(roundedTempo(a)==139.83);a.confidence=.8;a.bpm=139.5;CHECK(roundedTempo(a)==139.5);a.bpm=139.83;a.beats[12]+=.09;CHECK(roundedTempo(a)==139.83);std::cout<<"PASS: smart rounding / confidence / variable tempo\n";}
static void checkMergePads(){
 ba::Session session;ba::Analysis a;a.duration=20;session.reset(a);ba::State state;state.chops.resize(129);state.chops[0]={1,2};state.chops[1]={2,3};state.chops[2]={5,6};state.chops[128]={3,4};session.restore(state);
 CHECK(ba::mergeNeighbour(session.state(),0,true)==1);CHECK(!session.mergePads(0,2));CHECK(session.mergePads(0,1));CHECK(session.state().chops[0].start==1&&session.state().chops[0].end==3);CHECK(!ba::playablePad(session.state(),1));CHECK(ba::playablePad(session.state(),2));CHECK(!session.mergePads(0,128));CHECK(session.undo());CHECK(ba::playablePad(session.state(),1));CHECK(session.redo());CHECK(!ba::playablePad(session.state(),1));session.undo();session.toggleLock(1);CHECK(!session.mergePads(0,1));session.undo();session.setPitch(1,2);CHECK(!session.mergePads(0,1));session.undo();session.toggleReverse(1);CHECK(!session.mergePads(0,1));
}
static void checkPrecisionCut63(){
 Session s;Analysis a;a.duration=10;a.peaks={{1.04,1}};s.reset(a);State st;st.chops.resize(16);st.chops[0]={1,3};st.chops[1]={5,6};s.restore(st);
 CHECK(s.alignPadToAttack(0));CHECK(std::abs(s.state().chops[0].start-1.04)<1e-9);CHECK(std::abs(s.state().chops[0].end-3.04)<1e-9);CHECK(s.undo());
 CHECK(!s.splitPad(0,1.001));CHECK(s.splitPad(0,2));CHECK(s.state().chops[0].end==2);CHECK(s.state().chops[2].start==2);CHECK(s.state().chops[2].end==3);CHECK(s.state().chops[1].start==5);CHECK(s.undo());CHECK(!playablePad(s.state(),2));CHECK(s.redo());CHECK(playablePad(s.state(),2));s.toggleLock(0);CHECK(!s.splitPad(0,1.5));CHECK(!s.alignPadToAttack(0));
 for(auto& c:st.chops)c={1,3};s.restore(st);CHECK(!s.splitPad(0,2));
 std::cout<<"PASS: split / attack align / locks / full page / undo redo\n";
}
static void checkCreative66(){
 Analysis a;a.duration=40;a.bpm=120;a.confidence=.9;Session session;session.reset(a);State st;st.bpm=120;st.manualGrid=true;st.chops.resize(16);st.chops[0]={1,2};st.chops[1]={2,3};session.restore(st);
 Chop c=st.chops[0];c.pan=.5f;c.gain=.7f;c.pitch=3;c.attackMs=8;c.releaseMs=20;c.stemMask=1;c.choke=2;CHECK(session.setPadSettings(0,c));CHECK(session.state().chops[0].start==1);CHECK(session.state().chops[0].pan==.5f);CHECK(!session.mergePads(0,1));CHECK(session.splitPad(0,1.5));CHECK(session.state().chops[2].stemMask==1);CHECK(session.state().chops[2].releaseMs==20);CHECK(session.undo());CHECK(session.undo());CHECK(session.state().chops[0].stemMask==-1);CHECK(session.redo());session.toggleLock(0);CHECK(!session.setPadSettings(0,c));
 c=Chop{};c.start=.0104;c.end=.0494;std::vector<float> z(1000);for(int i=0;i<1000;++i)z[i]=.25f*std::sin(2*3.141592653589793*i/20.);CHECK(zeroCrossing(c,z.data(),z.data(),1000,10000));CHECK(std::abs(c.start-.0104)<=.0031);CHECK(std::abs(c.end-.0494)<=.0031);CHECK(std::abs(normalizedPadGain(c,z.data(),nullptr,1000,10000)-.89125/.25)<.001);
 auto loops=session.findLoops(3,2,1);CHECK(loops.changed==3);CHECK(session.state().chops[0].locked);for(int i=16;i<19;++i){auto p=session.state().chops[i];CHECK(std::abs(p.end-p.start-4)<1e-8);CHECK(p.customRange);if(i>16)CHECK(p.start>=session.state().chops[i-1].end-1e-8);}CHECK(session.undo());CHECK(!playablePad(session.state(),16));
 const int sr=8000,n=8000;std::vector<float> src(n,.4f),stem(n,.2f),other(n,.8f),left(1000),right(1000);StemMix mix;for(int i=0;i<4;++i){mix.left[i]=i==0?stem.data():other.data();mix.right[i]=mix.left[i];}Chop voice;voice.start=0;voice.end=.9;voice.customRange=true;voice.stemMask=1;voice.pan=1;voice.attackMs=0;voice.releaseMs=5;voice.choke=1;Player player;player.trigger(60,1,voice,sr,sr,1,1,Playback::OneShot);player.render(src.data(),src.data(),n,left.data(),right.data(),100,&mix);CHECK(std::abs(left[90])<1e-6);CHECK(std::abs(right[90]-.2f)<1e-6);voice.stemMask=2;voice.pan=0;player.trigger(61,1,voice,sr,sr,1,1,Playback::OneShot);std::fill(left.begin(),left.end(),0);std::fill(right.begin(),right.end(),0);player.render(src.data(),src.data(),n,left.data(),right.data(),100,&mix);CHECK(right[0]>.8f);CHECK(std::abs(right[90]-.8f)<1e-5);CHECK(std::abs(left[90]-.8f)<1e-5);
 voice.stemMask=0;player.reset();player.trigger(62,1,voice,sr,sr,1,1,Playback::OneShot);std::fill(left.begin(),left.end(),0);std::fill(right.begin(),right.end(),0);player.render(src.data(),src.data(),n,left.data(),right.data(),100,&mix);CHECK(std::abs(right[90])<1e-6);player.reset();player.trigger(62,1,voice,sr,sr,1,1,Playback::OneShot);player.render(src.data(),src.data(),n,left.data(),right.data(),100,nullptr);CHECK(std::abs(right[90]-.4f)<1e-6);
 std::vector<float> chord(sr*4);for(int i=0;i<(int)chord.size();++i){double t=i/double(sr);chord[i]=.2*(std::sin(2*3.141592653589793*130.8128*t)+std::sin(2*3.141592653589793*164.8138*t)+std::sin(2*3.141592653589793*195.9977*t));}auto k=estimateKey(chord.data(),nullptr,(int)chord.size(),sr);CHECK(k.root==0&&!k.minor);std::fill(chord.begin(),chord.end(),0);CHECK(estimateKey(chord.data(),nullptr,(int)chord.size(),sr).root==-1);
 std::cout<<"PASS: creative pad settings, merge compatibility, split inheritance, locks, undo, zero crossings, peak normalization, loop bounds/page, pan, per-pad stems, fallback, choke and key estimate\n";
}
int main(){try{checkCreative66();checkPrecisionCut63();checkMergePads();checkSmartRounding61();checkAttackAlignedV7();for(double bpm:{75.,120.,156.}){auto x=pulse(bpm,24,12000);auto old=analyse(x,12000,true,true,true,true);auto fresh=analyse(x,12000,true,true,true,true,true);CHECK(std::abs(old.bpm-fresh.bpm)<.00001);CHECK(old.confidence==fresh.confidence);}CHECK(analyse(std::vector<float>(12000*30),12000,true,true,true,true,true).confidence==0);checkFindRhythmicPhase();checkAdaptiveV5();checkSourceTransport();checkDirectReferenceApply();checkPlaybackDisplay();checkOnlineAndReferences();checkTerminalTitle();checkExtendedTempo();checkTempoConsensus();checkLiveDrift();
 checkStemMixer();
 checkHQ();
 checkVideoDisplay();checkBpmTitles();checkPadRanges();checkGridMoves();checkFreeMoves();checkLayout();checkPlayback();checkGrid();checkStrictGrid();checkPitch();checkMusicalGrid();checkAdaptiveAndGlobalPitch();
 for(double bpm:{75.,90.,120.,140.,175.}){auto a=analyse(pulse(bpm,24,12000),12000);std::cout<<"BPM "<<bpm<<" -> "<<a.bpm<<" confidence "<<a.confidence<<'\n';CHECK(std::abs(a.bpm-bpm)<4);CHECK(a.confidence>.2);}
 auto silence=analyse(std::vector<float>(24000),12000);CHECK(silence.confidence==0);CHECK(silence.peaks.empty());Session silent;silent.reset(silence);CHECK(silent.generate(Mode::Find,32).exhausted);CHECK(silent.state().chops.empty());
 auto a=analyse(pulse(120,180,12000),12000);Session s;s.reset(a);auto r=s.generate(Mode::Find,64,.5);CHECK(s.state().chops.size()==64);CHECK(r.changed==64);auto first=s.state();s.toggleLock(3);auto locked=s.state().chops[3];r=s.generate(Mode::Find,64,.5);CHECK(r.changed>50);CHECK(s.state().chops[3].start==locked.start);CHECK(s.undo());CHECK(s.state().chops[0].start==first.chops[0].start);CHECK(s.redo());CHECK(s.undo());s.setTempo(240);CHECK(!s.canRedo());CHECK(s.state().bpm==240);s.setTempo(120);CHECK(s.state().bpm==120);
 int exhausted=0;for(int i=0;i<100;++i){auto result=s.generate(Mode::Find,128,.25);exhausted+=result.exhausted;CHECK(!s.state().chops.empty());std::set<long long> times;for(auto c:s.state().chops){if(c.end==c.start)continue;CHECK(c.start>=0&&c.end<=a.duration&&c.end>c.start);CHECK(times.insert(std::llround(c.start*10000)).second);}CHECK(s.state().chops[3].start==locked.start);}CHECK(exhausted>0);std::cout<<"100 generations, pool exhaustion reported "<<exhausted<<" times\n";
 s.reset(a);s.generate(Mode::Slicer,1024,.25);CHECK(s.state().chops.size()==1024);s.setBank(7);CHECK(s.state().bank==7);auto st=s.state();s.restore(st);CHECK(s.state().chops.size()==1024);CHECK(!s.canUndo());
 Session shortS;shortS.reset(Analysis{.05,120,0,0,{{0,1}}});shortS.generate(Mode::Find,128,.25);CHECK(shortS.state().chops.empty());CHECK(shortS.generate(Mode::Find,128,.25).exhausted);
 Player p;std::vector<float> src(48000,1),l(512),rr(512);Chop c{.1,.3,false,false,1};p.trigger(60,1,c,48000,48000,1);p.render(src.data(),src.data(),(int)src.size(),l.data(),rr.data(),512);CHECK(l[100]>.95);CHECK(std::abs(p.positionSeconds(48000)-(.1+512./48000))<1e-8);p.off(60);std::fill(l.begin(),l.end(),0.0f);p.render(src.data(),nullptr,(int)src.size(),l.data(),nullptr,512);CHECK(l[200]==0);p.reset();c.reverse=true;p.trigger(61,1,c,48000,48000,2);p.render(src.data(),nullptr,(int)src.size(),l.data(),nullptr,512);CHECK(p.positionSeconds(48000)<.28);CHECK(p.positionSeconds(48000)>.27);std::cout<<"PASS: core, history, banks, bounds, MIDI voice gate, reverse and source clock\n";return 0;
 }catch(const std::exception&e){std::cerr<<e.what()<<'\n';return 1;}}
