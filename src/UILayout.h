#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <string_view>
namespace ba::ui {
struct Rect {int x=0,y=0,w=0,h=0;};
inline constexpr std::string_view terminalTitle="PALM SAMPLING ENGINE";
struct TitleFrame {int characters=0;bool cursor=true;};
inline constexpr std::array<int,20> titleKeyTimes{{75,91,68,105,83,72,108,64,92,78,99,67,85,110,73,96,69,88,102,76}};
static_assert(titleKeyTimes.size()==terminalTitle.size());
inline constexpr std::uint64_t titleDuration(){std::uint64_t total=0;for(int v:titleKeyTimes)total+=v;return total;}
inline TitleFrame terminalTitleFrame(std::uint64_t elapsedMs){
 int n=0;std::uint64_t total=0;
 for(int delay:titleKeyTimes){total+=delay;if(elapsedMs<total)break;++n;}
 // The caret is steady during typing, then flashes every 425 ms.
 return {n,n<(int)terminalTitle.size()||((elapsedMs-titleDuration())/425u)%2u==0};
}

inline constexpr std::array<std::uint32_t,16> padPalette{{0xff63d9a6,0xffe5ad65,0xff81aef0,0xffdb89c4,0xffc9d66b,0xff8fd8e8,0xffed8a82,0xffb8a0ed,0xff50b7a2,0xffe9d496,0xff708ee3,0xffdcafc4,0xff99c87b,0xff50b9df,0xffee996d,0xffa9a5d7}};
inline constexpr std::uint32_t padColourValue(int pad){return padPalette[(unsigned(std::max(0,pad))%16+unsigned(std::max(0,pad))/16*5)%16];}
inline std::array<double,2> playedRange(double origin,double position,double duration){if(!std::isfinite(origin)||!std::isfinite(position)||!std::isfinite(duration)||duration<=0)return {0,0};return {std::clamp(std::min(origin,position),0.,duration),std::clamp(std::max(origin,position),0.,duration)};}
enum Id {Title,FileName,Open,Undo,Redo,Audition,Video,TempoLabel,HostLabel,Bpm,Half,Double,Sync,Gate,CutsLabel,Mode,Count,Step,Find,Variation,StemImport,Vocals,Melody,Bass,Drums,WaveLabel,Wave,BankLabel,Bank,Pages,SourcePlay,SourceRestart,Mono,Snap,ZoomOut,ZoomIn,Pitch,VideoFull,VideoQuality,PitchScope,PitchReset,GridAuto,Pad0,Total=Pad0+16,Status=Total,StemGain0,StemGain1,StemGain2,StemGain3,VideoDetach,BpmOnline,Size};
using Layout=std::array<Rect,Size>;
inline int videoFrameIndex(double pos,int previous,int fps=24){if(!std::isfinite(pos)||pos<0)return std::max(0,previous);return (int)std::floor(std::min(pos,300.)*std::max(1,std::min(120,fps)));}
inline std::array<int,2> videoPreset(double ratio){if(!std::isfinite(ratio)||ratio<=0)ratio=16./9;ratio=std::clamp(ratio,.125,8.);constexpr int edge=640;return ratio>=1?std::array<int,2>{edge,std::max(1,(int)std::round(edge/ratio))}:std::array<int,2>{std::max(1,(int)std::round(edge*ratio)),edge};}
inline Layout layout(int width,int height){
 Layout l{};const int m=12,g=6,w=width-2*m;int y=m;
 auto put=[&](Id id,int x,int yy,int ww,int hh){l[id]={x,yy,ww,hh};};
 auto row=[&](int x,int yy,int ww,int hh,std::initializer_list<Id> ids){int n=(int)ids.size(),i=0;int free=ww-(n-1)*g;for(auto id:ids){int left=x+i*g+i*free/n;int right=x+i*g+(i+1)*free/n;put(id,left,yy,right-left,hh);++i;}};
 if(height>=550){put(Title,m,y,std::min(460,w-240),28);y+=37;put(Open,m,y,78,24);row(width-m-192,y,192,24,{Undo,Redo,Audition});put(FileName,m+86,y,w-286,24);y+=30;}else{int tw=std::min(330,w-294);put(Title,m,y,tw,28);put(Open,m+tw+6,y,66,28);put(FileName,m+tw+78,y,w-tw-278,28);row(width-m-192,y,192,28,{Undo,Redo,Audition});y+=34;}
 const int footer=22, bankRow=28, padGap=6, labelH=17;
 const int remaining=height-m-footer-y;
 const int padsH=std::clamp(remaining*22/100,86,176);
 const int bankY=height-m-footer-padsH-padGap-bankRow;
 const int mediaH=std::clamp((bankY-y-labelH-12)*61/100,168,390);
 const int rightW=std::clamp(w*43/100,294,470),leftW=w-rightW-10,rx=m+leftW+10;
 put(Video,m,y,leftW,mediaH-62);
 row(m,y+mediaH-56,leftW,24,{VideoFull,VideoDetach,VideoQuality,GridAuto});
 put(PitchScope,m,y+mediaH-26,48,26);put(Pitch,m+54,y+mediaH-26,leftW-112,26);put(PitchReset,m+leftW-52,y+mediaH-26,52,26);
 const int rh=std::clamp((mediaH-44)/6,22,42);int cy=y;
 put(TempoLabel,rx,cy,94,17);put(BpmOnline,rx+98,cy,94,17);put(HostLabel,rx+196,cy,rightW-196,17);cy+=19;
 int bw=rightW-2*g-82;put(Bpm,rx,cy,bw/2,rh);put(Half,rx+bw/2+g,cy,41,rh);put(Double,rx+bw/2+g+41+g,cy,41,rh);put(Sync,rx+bw/2+2*g+82+g,cy,rightW-(bw/2+3*g+82),rh);cy+=rh+4;
 put(CutsLabel,rx,cy,rightW-112,17);put(Gate,rx+rightW-108,cy,108,20);cy+=22;
 row(rx,cy,rightW,rh,{Mode,Count,Step});cy+=rh+4;
 put(Find,rx,cy,rightW*48/100,rh);put(Variation,rx+rightW*48/100+g,cy,rightW-rightW*48/100-g,rh);cy+=rh+4;
 put(StemImport,rx,cy,rightW,rh);cy+=rh+4;
 row(rx,cy,rightW,rh,{Vocals,Melody,Bass,Drums});
 row(rx,cy+rh+3,rightW,21,{StemGain0,StemGain1,StemGain2,StemGain3});
 y+=mediaH+30;put(WaveLabel,m,y,w-176,labelH);row(width-m-170,y,170,labelH,{Snap,ZoomOut,ZoomIn});y+=labelH;put(Wave,m,y,w,bankY-y-7);
 put(BankLabel,m,bankY,106,bankRow);put(Bank,m+110,bankY,104,bankRow);put(Pages,m+220,bankY,128,bankRow);put(Mono,width-m-280,bankY,80,bankRow);put(SourcePlay,width-m-194,bankY,108,bankRow);put(SourceRestart,width-m-80,bankY,80,bankRow);
 y=bankY+bankRow+padGap;int padH=(padsH-g)/2;for(int r=0;r<2;++r){int free=w-7*g;for(int c=0;c<8;++c){int left=m+c*g+c*free/8;int right=m+c*g+(c+1)*free/8;put(static_cast<Id>(Pad0+r*8+c),left,y+r*(padH+g),right-left,padH);}}
 put(Status,m,height-m-footer,w,footer);
 return l;
}
}
