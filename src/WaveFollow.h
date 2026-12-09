#pragma once
#include <algorithm>
#include <cmath>
namespace ba::ui {
inline double initialFollowZoom(double duration,double bpm){
 if(!std::isfinite(duration)||!std::isfinite(bpm)||duration<=0||bpm<=0)return 1.;
 return std::clamp(duration/(16.*60./bpm),1.,64.);
}
inline double initialFollowStart(double duration,double span,double lead){
 if(!std::isfinite(duration)||!std::isfinite(span)||!std::isfinite(lead)||duration<=0||span<=0)return 0.;
 return std::clamp(lead-span*.35,0.,std::max(0.,duration-span));
}
// Continuous camera: anchor the playing sample at 35% of the viewport,
// clamping only at the beginning/end. Both directions and cue jumps share it.
inline double followStart(double left,double span,double duration,double pos){
 if(!std::isfinite(left)||!std::isfinite(span)||!std::isfinite(duration)||!std::isfinite(pos)||span<=0||duration<=0||pos<0||pos>duration)return left;
 return std::clamp(pos-span*.35,0.,std::max(0.,duration-span));
}
// Three viewport widths of cached graphics. Shift the cached image instead
// of redrawing the beatgrid, waveform and cues every timer tick.
inline double cacheStart(double left,double span){return std::max(0.,left-span);}
inline int cacheOffset(double left,double cachedLeft,double span,int width){
 if(width<=0||span<=0)return 0;
 return static_cast<int>(std::lround((left-cachedLeft)*width/span));
}
inline bool cacheCovers(double left,double cachedLeft,double span,int width){
 if(width<=0||span<=0||!std::isfinite(left)||!std::isfinite(cachedLeft))return false;
 int offset=cacheOffset(left,cachedLeft,span,width);
 return offset>=0&&offset<=2*width;
}
}
