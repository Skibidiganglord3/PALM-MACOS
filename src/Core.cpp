#include "Core.h"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <limits>
#include <stdexcept>
namespace ba {
std::string youtubeVideoId(const std::string& url){
 const std::string prefixes[]={"https://www.youtube.com/watch?v=","https://youtube.com/watch?v=","https://m.youtube.com/watch?v=","https://youtu.be/","https://www.youtube.com/shorts/","https://youtube.com/shorts/","https://www.youtube.com/live/"};
 for(const auto& prefix:prefixes){if(url.compare(0,prefix.size(),prefix)!=0)continue;auto id=url.substr(prefix.size(),11);if(id.size()!=11||id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")!=std::string::npos)return {};auto tail=url.substr(prefix.size()+11);if(!tail.empty()&&tail[0]!='&'&&tail[0]!='?'&&tail[0]!='#')return {};return id;}return {};
}

static bool near(double a,double b,double eps=.025){return std::abs(a-b)<eps;}
static bool containsNear(const std::vector<double>& sorted,double t,double eps){auto it=std::upper_bound(sorted.begin(),sorted.end(),t-eps);return it!=sorted.end()&&near(*it,t,eps);}
double snapTime(double t,double bpm,double phase,double step){
 if(!std::isfinite(t)||!std::isfinite(bpm)||bpm<20||bpm>400||!std::isfinite(phase)||!std::isfinite(step)||step<=0)return t;
 double interval=60/bpm*std::clamp(step,.0625,16.);return phase+std::round((t-phase)/interval)*interval;
}
// Extrapolation beyond the first/last tracked beat uses the nearest interval.
static size_t mapSegment(double beat,size_t n){return (size_t)std::clamp(std::floor(beat),0.,double(n-2));}
static double mappedTime(double beat,const std::vector<double>& m,size_t i){return m[i]+(beat-double(i))*(m[i+1]-m[i]);}
double effectivePitch(const State& s,const Chop& c){return std::clamp(s.globalPitch+c.pitch,-24.,24.);}
double beatTime(double beat,const State& s,const std::vector<double>& m){if(!s.adaptive||m.size()<2)return s.phase+beat*(60/s.bpm);return mappedTime(beat,m,mapSegment(beat,m.size()));}
double beatIndex(double time,const State& s,const std::vector<double>& m){if(!s.adaptive||m.size()<2)return (time-s.phase)/(60/s.bpm);auto it=std::upper_bound(m.begin(),m.end(),time);size_t i=it==m.begin()?0:std::min(m.size()-2,size_t(it-m.begin()-1));return i+(time-m[i])/(m[i+1]-m[i]);}
double snapGrid(double t,const State& s,const std::vector<double>& m,double step){if(!std::isfinite(t)||!std::isfinite(step)||step<=0)return t;step=std::clamp(step,.0625,16.);return beatTime(std::round(beatIndex(t,s,m)/step)*step,s,m);}
// Track a locally varying beat clock, only accepting strong evidence near its predictions.
// We don't move a cue off a grid: the same map is used for display, cuts and playback.
static void trackBeats(Analysis& a){
 if(a.peaks.size()<12||a.confidence<.06)return;
 double nominal=60/a.bpm;
 auto weight=[](const Peak& p){return .35*p.strength+2*p.low+.25*p.mid;};
 double maxW=0;for(const auto& p:a.peaks)maxW=std::max(maxW,weight(p));
 if(maxW<=0)return;
 // Ignore isolated weak noise at the head. Find an early phase supported over several beats.
 auto start=std::find_if(a.peaks.begin(),a.peaks.end(),[&](const Peak& p){return weight(p)>.16*maxW;});if(start==a.peaks.end())return;
 double begin=start->time, best=-1, seed=begin, initial=nominal;
 auto stop=std::lower_bound(start,a.peaks.end(),begin+nominal*12,[](const Peak&p,double t){return p.time<t;});
 // Jointly estimate phase and local tempo. The narrow search avoids octave jumps.
 for(auto it=start;it!=stop&&it->time<begin+nominal*1.5;++it){if(weight(*it)<.13*maxW)continue;
  for(int j=-24;j<=24;++j){double period=nominal*(1+j*.004);double score=0;
   for(auto q=start;q!=stop;++q){double d=std::remainder(q->time-it->time,period);score+=weight(*q)*std::exp(-d*d/(2*.022*.022));}
   score*=1-.10*std::abs(j)/24.;if(score>best){best=score;seed=it->time;initial=period;}
  }}
 if(best<=0)return;
 // Track both small tempo changes and cumulative drift; don't chase every offbeat.
 std::vector<double> beats{seed};std::vector<std::pair<size_t,double>> anchors{{0,seed}};
 double period=initial;size_t lastMatch=0;double lastTime=seed;int misses=0;
 for(size_t k=1;k<10000;++k){double predicted=beats.back()+period;if(predicted>a.duration+nominal)break;
  double radius=std::min(.105,period*.20);auto it=std::lower_bound(a.peaks.begin(),a.peaks.end(),predicted-radius,[](const Peak&p,double t){return p.time<t;});
  const Peak* match=nullptr;double score=0;for(;it!=a.peaks.end()&&it->time<=predicted+radius;++it){double w=weight(*it);if(w<.12*maxW)continue;double d=(it->time-predicted)/radius;double q=w*std::exp(-2*d*d);if(q>score){score=q;match=&*it;}}
  if(match&&match->time-beats.back()>nominal*.68&&match->time-beats.back()<nominal*1.32){
   double observed=(match->time-lastTime)/double(k-lastMatch);if(k-lastMatch<=8&&observed>nominal*.80&&observed<nominal*1.20)period=std::clamp(.72*period+.28*observed,nominal*.80,nominal*1.20);
   beats.push_back(match->time);anchors.emplace_back(k,match->time);lastMatch=k;lastTime=match->time;misses=0;
  }else{beats.push_back(predicted);++misses;}
 }
 if(beats.size()<16||anchors.size()<12||anchors.size()<beats.size()*.55)return;
 // Fill gaps between measured anchors by interpolation, not arbitrary phase jumps.
 for(size_t i=1;i<anchors.size();++i){auto [k0,t0]=anchors[i-1];auto [k1,t1]=anchors[i];if(k1-k0>8)continue;double d=(t1-t0)/double(k1-k0);for(size_t k=k0+1;k<k1;++k)beats[k]=t0+(k-k0)*d;}
 for(size_t k=1;k<beats.size();++k)if(beats[k]-beats[k-1]<nominal*.65||beats[k]-beats[k-1]>nominal*1.35)return;
 // Compare against the best straight grid, so ordinary electronic tracks remain straight.
 double sw=0,sx=0,sy=0,sxx=0,sxy=0;for(auto [k,t]:anchors){double x=double(k);++sw;sx+=x;sy+=t;sxx+=x*x;sxy+=x*t;}
 double den=sw*sxx-sx*sx;if(den<=0)return;double fit=(sw*sxy-sx*sy)/den,offset=(sy-fit*sx)/sw;if(fit<nominal*.90||fit>nominal*1.10)return;
 std::vector<double> errors;for(auto [k,t]:anchors)errors.push_back(std::abs(t-offset-fit*k));auto q=errors.begin()+errors.size()*8/10;std::nth_element(errors.begin(),q,errors.end());
 if(*q<.018){ // stable tempo: use the refined fit only if it agrees with the original clock
  if(std::abs(fit-nominal)<.002&&std::abs(std::remainder(offset-a.phase,nominal))<.025){a.bpm=60/fit;a.phase=std::fmod(offset,fit);if(a.phase<0)a.phase+=fit;}return;
 }
 // Reject unreliable tracking if it drifts away from the actual signal after long gaps.
 if(anchors.back().first+8<beats.size())return;
 // Extrapolate back to first valid grid point if the selected phase started one beat late.
 while(beats.front()-initial>=0&&beats.front()-initial>=a.leadIn-.025)beats.insert(beats.begin(),beats.front()-initial);
 a.bpm=60/fit;a.phase=beats.front();a.beats=std::move(beats);
}
// A second, local clock for recordings whose long-term autocorrelation is weak.
// Only use this path when bass attacks independently support a mostly continuous beat chain.
static bool trackLiveChain(Analysis& a){
 if(a.peaks.size()<9||a.duration<4)return false;
 double peak=0;for(auto& p:a.peaks)peak=std::max(peak,p.low);
 if(peak<.018)return false;
 std::vector<double> times;for(auto& p:a.peaks)if(p.low>=.24*peak&&p.low>=.25*p.mid){if(times.empty()||p.time-times.back()>=.12)times.push_back(p.time);}
 if(times.size()<9||times.back()-times.front()<a.duration*.70)return false;
 std::vector<double> gaps;for(size_t i=1;i<times.size();++i){double d=times[i]-times[i-1];if(d>=.24&&d<=1.35)gaps.push_back(d);}
 if(gaps.size()<times.size()*.72)return false;
 auto median=[](std::vector<double> v){auto mid=v.begin()+v.size()/2;std::nth_element(v.begin(),mid,v.end());return *mid;};
 double nominal=median(gaps);if(nominal<.267||nominal>1.20)return false;
 size_t direct=0,skipped=0;double period=nominal;std::vector<double> map{times.front()},local;
 for(size_t i=1;i<times.size();++i){double gap=times[i]-times[i-1];int n=1;double d=gap;
  if(gap>nominal*1.48){n=(int)std::round(gap/period);if(n<2||n>4)return false;d=gap/n;if(std::abs(d/period-1)>.20)return false;skipped+=n-1;}else ++direct;
  if(d<nominal*.66||d>nominal*1.44||d<.24||d>1.5)return false;
  if(i>2&&std::abs(d/period-1)>.29)return false;
  for(int k=1;k<=n;++k)map.push_back(k==n?times[i]:times[i-1]+k*d);
  local.push_back(d);period=.55*period+.45*d;
 }
 if(direct<times.size()*.75||skipped>map.size()*.15||map.size()<10)return false;
 // A variable grid must improve a straight clock substantially. Do not warp a
 // constant beat because of a few timing errors or an isolated fill.
 double n=double(map.size()),sx=n*(n-1)*.5,sxx=n*(n-1)*(2*n-1)/6,sy=0,sxy=0;
 for(size_t i=0;i<map.size();++i){sy+=map[i];sxy+=i*map[i];}double fit=(n*sxy-sx*sy)/(n*sxx-sx*sx),offset=(sy-fit*sx)/n;
 if(fit<=0||!std::isfinite(fit))return false;
 std::vector<double> residual;for(size_t i=0;i<map.size();++i)residual.push_back(std::abs(map[i]-offset-fit*i));auto q=residual.begin()+residual.size()*8/10;std::nth_element(residual.begin(),q,residual.end());if(*q<.030)return false;
 std::sort(local.begin(),local.end());if(local[local.size()*9/10]-local[local.size()/10]<nominal*.035)return false;
 // If the earlier tracker already agrees, retain its tested, interpolated grid.
 if(a.beats.size()>1){size_t good=0;for(double t:times){auto it=std::lower_bound(a.beats.begin(),a.beats.end(),t-.025);if(it!=a.beats.end()&&std::abs(*it-t)<=.025)++good;}if(good>=times.size()*.93&&std::abs(double(a.beats.size())/map.size()-1)<.06)return false;}
 double first=map[1]-map[0],last=map.back()-map[map.size()-2];while(map.front()-first>=std::max(0.,a.leadIn-.025))map.insert(map.begin(),map.front()-first);while(map.back()+last<=a.duration+last) {map.push_back(map.back()+last);if(map.back()>=a.duration)break;}
 a.bpm=60/fit;a.phase=map.front();a.beats=std::move(map);a.confidence=std::max(a.confidence,.50);return true;
}
// Independent fixed-clock estimator: fold attacks onto candidate subdivisions.
// Absolute timestamps (rather than a single autocorrelation lag) penalise drift.
static TempoFit pulseFit(const Analysis& a,double bpm){
 TempoFit fit;fit.bpm=bpm;if(!std::isfinite(bpm)||bpm<40||bpm>240||a.duration<2||a.peaks.size()<6)return fit;
 const double period=60/bpm,tau=6.283185307179586;double r[3]{},im[3]{},total[3]{};std::array<double,4> sr{},si{},sw{};double mass=0,first=a.duration,last=0;int count=0;
 const size_t stride=std::max<size_t>(1,a.peaks.size()/1800);
 for(size_t i=0;i<a.peaks.size();i+=stride){const auto& p=a.peaks[i];double w=.12*p.strength+2.5*p.low+.65*p.mid;if(w<.015)continue;double ang=tau*p.time/period,c=std::cos(ang),s=std::sin(ang),c2=c*c-s*s,s2=2*c*s,c4=c2*c2-s2*s2,s4=2*c2*s2;double w0=2.8*p.low+.45*p.mid+.05*p.strength,w1=w,w2=.3*p.strength+p.low+.7*p.mid+.15*p.high;r[0]+=w0*c;im[0]+=w0*s;total[0]+=w0;r[1]+=w1*c2;im[1]+=w1*s2;total[1]+=w1;r[2]+=w2*c4;im[2]+=w2*s4;total[2]+=w2;int k=std::clamp(int(4*p.time/a.duration),0,3);sr[k]+=w1*c2;si[k]+=w1*s2;sw[k]+=w1;mass+=w;first=std::min(first,p.time);last=std::max(last,p.time);++count;}
 if(count<6||mass<=0||last-first<a.duration*.55)return fit;double c0=std::hypot(r[0],im[0])/std::max(1e-12,total[0]),c1=std::hypot(r[1],im[1])/std::max(1e-12,total[1]),c2=std::hypot(r[2],im[2])/std::max(1e-12,total[2]);double worst=1;for(int k=0;k<4;++k){if(sw[k]<mass*.025)return fit;worst=std::min(worst,std::hypot(sr[k],si[k])/sw[k]);}
 fit.score=.42*c0+.32*c1+.16*c2+.10*worst;
 // Phase from the strongest fundamental component; confirm against actual onsets.
 fit.phase=std::atan2(im[0],r[0])*period/tau;if(fit.phase<0)fit.phase+=period;
 double subphase=std::atan2(im[1],r[1])*period/(2*tau);if(subphase<0)subphase+=period*.5;
 if(c1>.45){double p0=subphase,p1=subphase+period*.5;fit.phase=std::abs(std::remainder(fit.phase-p0,period))<std::abs(std::remainder(fit.phase-p1,period))?p0:p1;}
 fit.support=worst;return fit;
}
static TempoFit chooseClock(const Analysis& a,double prior){
 TempoFit best;double bestRank=-1;for(double b=40;b<=240;b+=.25){auto f=pulseFit(a,b);double rank=f.score-.035*std::abs(std::log2(b/std::clamp(prior,40.,240.)));if(rank>bestRank){bestRank=rank;best=f;}}
 double centre=best.bpm;for(int i=-20;i<=20;++i){double b=centre+i*.0125;auto f=pulseFit(a,b);double rank=f.score-.035*std::abs(std::log2(b/std::clamp(prior,40.,240.)));if(rank>bestRank){bestRank=rank;best=f;}}
 // Near octave aliases are genuinely ambiguous; preserve the prior metrical interpretation.
 auto old=pulseFit(a,prior);double ratio=best.bpm/std::max(1.,prior);if((std::abs(ratio-2)<.025||std::abs(ratio-.5)<.0125)&&old.score>=best.score-.075)best=old;
 // Refine on a half-beat lattice with narrow residuals across the entire recording.
 double p=60/std::max(1.,best.bpm),phase=best.phase;for(int pass=0;pass<3;++pass){double w=0,x=0,y=0,xx=0,xy=0;int n=0;for(auto& q:a.peaks){double k=std::round((q.time-phase)/(p*.5))*.5,d=q.time-phase-k*p;if(std::abs(d)>.018)continue;double z=(.1*q.strength+2*q.low+.6*q.mid)*std::exp(-d*d/(2*.010*.010));w+=z;x+=z*k;y+=z*q.time;xx+=z*k*k;xy+=z*k*q.time;++n;}double den=w*xx-x*x;if(n<8||den<1e-9)break;double np=(w*xy-x*y)/den;if(np<=0||std::abs(np/p-1)>.003)break;phase=(y-np*x)/w;p=np;}
 auto refined=pulseFit(a,60/p);if(refined.score>=best.score-.012){best=refined;best.phase=std::fmod(phase,p);if(best.phase<0)best.phase+=p;}return best;
}
TempoFit verifyTempoReference(const Analysis& a,double bpm){auto f=pulseFit(a,bpm);auto best=chooseClock(a,a.bpm);double ratio=bpm/std::max(1.,best.bpm);bool octave=std::abs(ratio-2)<.03||std::abs(ratio-.5)<.015;f.accepted=a.beats.empty()&&f.score>=.48&&f.support>=.35&&f.score>=best.score-(octave?.10:.035)&& (octave||std::abs(bpm-best.bpm)<=.5);return f;}

// Additional locally normalized, multiband tracking for weak fixed-clock fits.
// Candidate paths use actual onset timestamps, with penalties for missing beats
// and abrupt period changes. Replace an existing grid only on strong improvement.
static bool trackMultiband(Analysis& a){
 if(a.duration<8||a.peaks.size()<16)return false;
 if(a.beats.empty()&&a.bpm>=90&&pulseFit(a,a.bpm).score>.74)return false;
 struct Node{double t,w,period=0,score=0;int prev=-1,skip=1,n=1;};
 std::vector<Node> nodes;
 for(size_t i=0;i<a.peaks.size();){size_t j=i+1;double begin=a.peaks[i].time;
  while(j<a.peaks.size()&&a.peaks[j].time<begin+8)++j;
  double lo=0,mid=0;for(size_t k=i;k<j;++k){lo=std::max(lo,a.peaks[k].low);mid=std::max(mid,a.peaks[k].mid);}
  for(size_t k=i;k<j;++k){const auto& p=a.peaks[k];double l=lo>.012?p.low/lo:0,m=mid>.012?p.mid/mid:0;
   double w=std::max(l,.85*m);if(w<.28||p.low+.6*p.mid<.014)continue;
   if(!nodes.empty()&&p.time-nodes.back().t<.075){if(w>nodes.back().w)nodes.back()={p.time,w};}else nodes.push_back({p.time,w});}
  i=j;
 }
 if(nodes.size()<12||nodes.size()>15000)return false;
 std::vector<double> bestMap;double bestRank=0,bestPeriod=0,bestSupport=0;
 for(double bpm=48;bpm<=210;bpm+=2){double nominal=60/bpm;
  auto v=nodes;int end=-1;double best=0;
  for(size_t i=0;i<v.size();++i){auto& q=v[i];q.score=q.w;q.period=nominal;
   for(int j=int(i)-1;j>=0;--j){const auto& p=v[j];double gap=q.t-p.t;if(gap>nominal*3.75)break;if(gap<nominal*.70)continue;
    int n=int(std::round(gap/p.period));if(n<1||n>3)continue;double d=gap/n;
    if(d<nominal*.72||d>nominal*1.30||std::abs(d/p.period-1)>.23)continue;
    double err=std::log(d/p.period);double val=p.score+q.w-.20-.60*(n-1)-9*err*err;
    if(val>q.score){q.score=val;q.prev=j;q.skip=n;q.period=.62*p.period+.38*d;q.n=p.n+1;}
   }
   if(q.score>best){best=q.score;end=int(i);}
  }
  if(end<0||v[end].n<12)continue;
  std::vector<int> path;for(int k=end;k>=0;k=v[k].prev)path.push_back(k);std::reverse(path.begin(),path.end());
  double span=v[path.back()].t-v[path.front()].t,active=nodes.back().t-nodes.front().t;
  if(span<active*.82||span<8)continue;
  std::vector<double> map{v[path.front()].t};double mass=v[path.front()].w;
  for(size_t k=1;k<path.size();++k){auto& q=v[path[k]];double t=map.back(),d=(q.t-t)/q.skip;for(int n=1;n<=q.skip;++n)map.push_back(t+n*d);mass+=q.w;}
  double support=double(path.size())/map.size();if(support<.79)continue;
  double avg=span/(map.size()-1);if(avg<.27||avg>1.25)continue;
  double hit=0,total=0;for(const auto& q:nodes){if(q.t<map.front()||q.t>map.back())continue;auto it=std::lower_bound(map.begin(),map.end(),q.t);double d=it==map.end()?1e9:std::abs(*it-q.t);if(it!=map.begin())d=std::min(d,std::abs(*std::prev(it)-q.t));total+=q.w;if(d<.045)hit+=q.w;}
  double rank=(.62*(mass/map.size())*support+.38*hit/std::max(1e-9,total))*(span/active)-.06*std::abs(std::log2((60/avg)/a.bpm));
  if(rank>bestRank){bestRank=rank;bestMap=std::move(map);bestPeriod=avg;bestSupport=support;}
 }
 if(bestMap.size()<12||bestRank<.38)return false;
 auto coverage=[&](const std::vector<double>& map,double p,double phase){double hits=0,total=0;
  for(const auto& q:nodes){if(q.t<bestMap.front()||q.t>bestMap.back())continue;double d;
   if(map.empty())d=std::abs(std::remainder(q.t-phase,p));else{auto it=std::lower_bound(map.begin(),map.end(),q.t);d=it==map.end()?1e9:std::abs(*it-q.t);if(it!=map.begin())d=std::min(d,std::abs(*std::prev(it)-q.t));}
   total+=q.w;if(d<.045)hits+=q.w;
  }return hits/std::max(1e-9,total);};
 double old=coverage(a.beats,60/a.bpm,a.phase),fresh=coverage(bestMap,bestPeriod,bestMap.front());
 if(fresh<.50||fresh<old+.15)return false;
 const double ratio=60/(bestPeriod*a.bpm);
 if(ratio>1.6&&(a.bpm>=90||fresh<.8||bestSupport<.9))return false;
 if(ratio<.75)return false;
 double sx=0,sy=0,sxx=0,sxy=0,n=double(bestMap.size());for(size_t k=0;k<bestMap.size();++k){sx+=k;sy+=bestMap[k];sxx+=double(k)*k;sxy+=k*bestMap[k];}
 double p=(n*sxy-sx*sy)/(n*sxx-sx*sx),phase=(sy-p*sx)/n;if(p<=0||!std::isfinite(p))return false;
 std::vector<double> errors;for(size_t k=0;k<bestMap.size();++k)errors.push_back(std::abs(bestMap[k]-phase-k*p));std::sort(errors.begin(),errors.end());
 a.bpm=60/p;a.confidence=std::clamp(.45+.35*bestSupport*fresh,0.,.85);
 if(errors[errors.size()*8/10]<.022){a.phase=std::fmod(phase,p);if(a.phase<0)a.phase+=p;a.beats.clear();}
 else {a.phase=bestMap.front();a.beats=std::move(bestMap);}
 return true;
}

// Circular attack histogram: O(number of peaks + small histogram), independent of audio thread.
static double fitAttackPhase(const Analysis& a,double bpm){
 const double period=60./bpm;const int n=std::max(16,int(std::ceil(period/.005)));const double dt=period/n;
 std::vector<double> bins(n,0.);for(const auto& p:a.peaks){double phase=std::fmod(p.time,period);if(phase<0)phase+=period;int i=std::min(n-1,int(phase/dt));bins[i]+=.12*p.strength+2.*p.low+.65*p.mid;}
 double best=-1;int index=0;const int radius=std::max(1,int(std::ceil(.025/dt)));
 for(int i=0;i<n;++i){double score=0;for(int j=-radius;j<=radius;++j)score+=bins[(i+j+n)%n]*std::exp(-.5*std::pow(j*dt/.012,2));if(score>best){best=score;index=i;}}
 double centre=(index+.5)*dt,sum=0,mass=0;for(const auto& p:a.peaks){double d=std::remainder(p.time-centre,period);if(std::abs(d)>.023)continue;double w=(.12*p.strength+2.*p.low+.65*p.mid)*std::exp(-.5*std::pow(d/.012,2));sum+=w*d;mass+=w;}
 if(mass>0)centre+=sum/mass;centre=std::fmod(centre,period);return centre<0?centre+period:centre;
}
Analysis analyse(const std::vector<float>& x,double sr,bool modern,bool consensus,bool reworked,bool adaptiveV5,bool adaptiveV6,bool adaptiveV7){
    Analysis a; a.attackAligned=adaptiveV7; if(!std::isfinite(sr)||sr<1000||x.empty()) return a; a.duration=x.size()/sr;
    // Multiband onset novelty: bass/kick, melodic/vocal body, bright attacks.
    // Causal two-pole low-pass reduces hi-hat leakage into the kick band.
    const int hop=std::max(1,(int)std::round(sr/200)); const double dt=hop/sr;
    const double loA=1-std::exp(-2*3.141592653589793*150/sr), midA=1-std::exp(-2*3.141592653589793*1800/sr);
    double lo1=0,lo2=0,mi1=0,mi2=0;
    std::vector<double> env;std::vector<std::array<double,3>> bands;
    env.reserve(x.size()/hop+1);bands.reserve(x.size()/hop+1);std::array<double,3> prev{};
    for(size_t i=0;i<x.size();i+=hop){std::array<double,3> energy{};const auto e=std::min(x.size(),i+(size_t)hop);
        for(size_t j=i;j<e;++j){double v=std::isfinite(x[j])?x[j]:0;lo1+=loA*(v-lo1);lo2+=loA*(lo1-lo2);mi1+=midA*(v-mi1);mi2+=midA*(mi1-mi2);
          double b=lo2,m=mi2-lo2,h=v-mi2;energy[0]+=b*b;energy[1]+=m*m;energy[2]+=h*h;}
        std::array<double,3> novelty{};double total=energy[0]+energy[1]+energy[2]+1e-20;
        for(int k=0;k<3;++k){double z=std::log1p(60*std::sqrt(energy[k]/(e-i)));novelty[k]=std::max(0.,z-prev[k]);prev[k]=z;}
        // Bass evidence requires actual low-band energy, not merely a bright edge.
        novelty[0]*=std::min(1.,3*energy[0]/total);bands.push_back(novelty);
        env.push_back(1.65*novelty[0]+.9*novelty[1]+.65*novelty[2]);
    }
    // Leading silence detection on original analysis samples (no destructive trim).
    double peakAmplitude=0;for(float v:x)if(std::isfinite(v))peakAmplitude=std::max(peakAmplitude,std::abs(double(v)));
    const double threshold=std::max(1e-5,peakAmplitude*.006);for(size_t i=0;i<x.size();++i)if(std::isfinite(x[i])&&std::abs(x[i])>=threshold){a.leadIn=i/sr;break;}
    if(env.size()<100)return a;
    double mean=std::accumulate(env.begin(),env.end(),0.0)/env.size(),maximum=*std::max_element(env.begin(),env.end());
    if(maximum<1e-5)return a;
    for(size_t i=0;i<env.size();++i){if(env[i]<std::max(mean*1.6,maximum*.035))continue;if(i&&env[i]<env[i-1])continue;if(i+1<env.size()&&env[i]<env[i+1])continue;
        // Backtrack to the first rising frame (bounded to 15 ms), not the peak of the kick.
        size_t onset=i;while(onset>0&&i-onset<3&&env[onset-1]>.12*env[i]&&env[onset-1]<=env[onset])--onset;
        auto b=bands[i];Peak p{onset*dt,env[i]/maximum,b[0]/maximum,b[1]/maximum,b[2]/maximum};
        if(!a.peaks.empty()&&p.time-a.peaks.back().time<.035){if(p.strength>a.peaks.back().strength)a.peaks.back()=p;}else a.peaks.push_back(p);
    }
    int bestLag=0; double best=-1; double stablePeriod=0,stablePhase=0,stableConfidence=0;
    // Evaluate pulse periodicity in the low/mid band as well as the full onset envelope.
    // Fast hats alone should not determine the fundamental tempo.
    std::vector<double> pulse;double pulseMean=0;if(modern){pulse.reserve(bands.size());for(auto b:bands){pulse.push_back(2.4*b[0]+.8*b[1]);pulseMean+=pulse.back();}pulseMean/=pulse.size();}
    for(int lag=(int)std::round(60./(modern?220:190)/dt);lag<=(int)std::round(60./(modern?50:65)/dt);++lag){if((size_t)lag>=env.size()/2)break;double xy=0,xx=0,yy=0,px=0,pp=0,qq=0;
        for(size_t i=lag;i<env.size();++i){double u=env[i]-mean,v=env[i-lag]-mean;xy+=u*v;xx+=u*u;yy+=v*v;if(modern){double a=pulse[i]-pulseMean,b=pulse[i-lag]-pulseMean;px+=a*b;pp+=a*a;qq+=b*b;}}
        double corr=xy/std::max(1e-12,std::sqrt(xx*yy));double bpm=60./(lag*dt);if(modern&&pp>1e-10&&qq>1e-10)corr=.65*corr+.35*px/std::sqrt(pp*qq);double score=corr*(1.-.055*std::abs(std::log2(bpm/115.)));if(score>best){best=score;bestLag=lag;}}
    // A short-lag peak can be caused by fills, swing or a loud offbeat.
    // Require consistent recurrence at several independent distances, not just one beat.
    if(modern&&consensus&&bestLag&&a.duration>=5&&a.peaks.size()>=12){
      const int maxLag=std::min<int>(int(env.size()/2),int(8*60./50/dt)+2);
      std::vector<double> corr(maxLag+1,0.), smooth(env.size()), bass(env.size());
      for(size_t i=0;i<env.size();++i){double sum=0,w=0,b=0;for(int j=-3;j<=3;++j){auto k=(long long)i+j;if(k<0||k>=(long long)env.size())continue;double z=4-std::abs(j);sum+=z*env[k];b+=z*pulse[k];w+=z;}smooth[i]=sum/w;bass[i]=b/w;}
      double sm=std::accumulate(smooth.begin(),smooth.end(),0.)/smooth.size(),bm=std::accumulate(bass.begin(),bass.end(),0.)/bass.size();
      for(int lag=1;lag<=maxLag;++lag){double xy=0,xx=0,yy=0,ab=0,aa=0,bb=0;for(size_t i=lag;i<env.size();i+=2){double u=smooth[i]-sm,v=smooth[i-lag]-sm,x=bass[i]-bm,y=bass[i-lag]-bm;xy+=u*v;xx+=u*u;yy+=v*v;ab+=x*y;aa+=x*x;bb+=y*y;}corr[lag]=.55*xy/std::max(1e-12,std::sqrt(xx*yy))+.45*ab/std::max(1e-12,std::sqrt(aa*bb));}
      auto at=[&](double lag){int i=int(lag);if(i<1||i>=maxLag)return 0.;return corr[i]+(lag-i)*(corr[i+1]-corr[i]);};
      auto score=[&](double lag){double sum=0,w=0;const double weights[]={.36,.22,.10,.21,.11};int n=0;for(int k:{1,2,3,4,8}){double z=weights[n++];if(k*lag>=maxLag||k*lag*dt>a.duration*.35)continue;sum+=z*at(k*lag);w+=z;}return w>0?sum/w:0.;};
      // Phase coherence of bass/mid attacks over the whole track. This rejects nearby
      // tempos whose grid steadily drifts, even when short correlations look strong.
      auto coherence=[&](double lag){double re=0,im=0,sw=0,re2=0,im2=0,sw2=0;for(const auto& p:a.peaks){double w=2*p.low+.35*p.mid;double angle=6.283185307179586*p.time/(lag*dt);re+=w*std::cos(angle);im+=w*std::sin(angle);sw+=w;double z=.2*p.strength+p.low+.5*p.mid;re2+=z*std::cos(2*angle);im2+=z*std::sin(2*angle);sw2+=z;}return .7*std::hypot(re,im)/std::max(1e-12,sw)+.3*std::hypot(re2,im2)/std::max(1e-12,sw2);};
      auto combined=[&](double lag){return .62*score(lag)+.38*coherence(lag);};
      double selected=bestLag, merit=combined(bestLag), original=merit;
      for(double bpm=50;bpm<=220;bpm+=.25){double lag=60/(bpm*dt);double q=combined(lag);if(q>merit){selected=lag;merit=q;}}
      // Prefer the previous metrical interpretation in near ties (half/double tempo).
      // Stronger evidence across multiple beats may replace a spurious short-lag winner.
      // Refine the fractional lag before fitting a stable clock. Never fit an
      // arbitrary onset 120 ms away (that can silently bend a correct BPM).
      double bpm0=60/(selected*dt);for(int k=-12;k<=12;++k){double bpm=bpm0+k*.025;if(bpm<50||bpm>220)continue;double lag=60/(bpm*dt),q=combined(lag);if(q>merit){selected=lag;merit=q;}}
      double ratio=selected/bestLag;
      if(merit>.30&&coherence(selected)>.32&&!(ratio>1.90&&ratio<2.10)){
        double period=selected*dt, phase=0, strongest=-1;
        auto weight=[](const Peak& p){return .15*p.strength+2*p.low+.35*p.mid;};
        for(double f=0;f<period;f+=dt){double v=0;for(auto& p:a.peaks){double d=std::remainder(p.time-f,period);v+=weight(p)*std::exp(-d*d/(2*.018*.018));}if(v>strongest){strongest=v;phase=f;}}
        double base=period;int anchors=0;double coverage=0;
        for(int pass=0;pass<3;++pass){double sw=0,sx=0,sy=0,sxx=0,sxy=0,total=0;anchors=0;double first=a.duration,last=0;for(auto& p:a.peaks){double w=weight(p);total+=w;double k=std::round((p.time-phase)/period),d=p.time-phase-k*period;if(std::abs(d)>.026)continue;w*=std::exp(-d*d/(2*.018*.018));sw+=w;sx+=w*k;sy+=w*p.time;sxx+=w*k*k;sxy+=w*k*p.time;first=std::min(first,p.time);last=std::max(last,p.time);++anchors;}
          double den=sw*sxx-sx*sx;coverage=sw/std::max(1e-12,total);if(anchors<10||den<1e-9||last-first<a.duration*.55){anchors=0;break;}double next=(sw*sxy-sx*sy)/den;if(std::abs(next/base-1)>.005){anchors=0;break;}phase=(sy-next*sx)/sw;period=next;}
        // A genuinely fixed tempo has support in every quarter of the recording.
        // Do not flatten a human performance just because one section is steady.
        std::array<double,4> hits{}, totals{};std::array<int,4> counts{};
        for(auto& p:a.peaks){int section=std::clamp(int(4*p.time/a.duration),0,3);double w=weight(p);totals[section]+=w;double d=std::remainder(p.time-phase,period);if(std::abs(d)<.022){hits[section]+=w;++counts[section];}}
        bool consistent=true;for(int k=0;k<4;++k)if(counts[k]<2||hits[k]<.28*totals[k])consistent=false;
        if(anchors>=10&&coverage>.23&&consistent){stablePeriod=period;stablePhase=std::fmod(phase,period);if(stablePhase<0)stablePhase+=period;stableConfidence=merit;}
      }
      if(merit>original+.035&&merit>.12&&std::abs(ratio-2)>.08&&std::abs(ratio-.5)>.04){bestLag=(int)std::round(selected);best=std::max(best,merit);}
    }
    // Resolve a half-tempo alias using actual repeated onsets, not just hop correlation.
    if(bestLag>0&&60./(bestLag*dt)*2<=(modern?220:192)){double half=bestLag*dt*.5,total=0,matched=0,lowTotal=0,lowMatched=0;
      for(const auto& p:a.peaks){if(p.time+half>=a.duration-.05)continue;double w=p.strength+2*p.low;total+=w;lowTotal+=p.low;double t=p.time+half;
        auto it=std::lower_bound(a.peaks.begin(),a.peaks.end(),t-.025,[](const Peak& q,double v){return q.time<v;});double match=0,lowMatch=0;
        for(;it!=a.peaks.end()&&it->time<=t+.025;++it){match=std::max(match,std::min(w,it->strength+2*it->low));lowMatch=std::max(lowMatch,std::min(p.low,it->low));}matched+=match;lowMatched+=lowMatch;}
      if(total>0&&(!adaptiveV7||best>.25)&&(matched/total>.84||(lowTotal>total*.08&&lowMatched/lowTotal>.73)))bestLag=(int)std::round(bestLag*.5);}
    if(bestLag&&best>.08){a.bpm=60./(bestLag*dt);a.confidence=std::clamp(best,0.,1.);double period=60/a.bpm;
        if(modern){ // Sub-hop tempo refinement from repeated low/mid onset anchors.
          std::vector<double> shortIntervals;for(size_t i=0;i<a.peaks.size();++i){auto& p=a.peaks[i];if(p.low+.25*p.mid<.025)continue;for(int n:{1,2,4,8}){double target=p.time+n*period;auto it=std::lower_bound(a.peaks.begin()+i+1,a.peaks.end(),target-.045,[](const Peak& q,double t){return q.time<t;});double bestDist=.045;const Peak* found=nullptr;for(;it!=a.peaks.end()&&it->time<=target+.045;++it){if(it->low+.25*it->mid<.025)continue;double dist=std::abs(it->time-target);if(dist<bestDist){bestDist=dist;found=&*it;}}if(found)shortIntervals.push_back((found->time-p.time)/n);}}
          if(shortIntervals.size()>=12){auto mid=shortIntervals.begin()+shortIntervals.size()/2;std::nth_element(shortIntervals.begin(),mid,shortIntervals.end());if(std::abs(*mid-period)<.009){period=*mid;a.bpm=60/period;}}
        }
        // Refine the coarse autocorrelation lag using longer onset intervals.
        // This reduces accumulated beat-grid drift due to the 10 ms analysis hop.
        std::vector<double> estimates;
        for(size_t i=0;i<a.peaks.size();++i){auto t=a.peaks[i].time;double beats=(t+32*period<a.duration)?32:8;double target=t+beats*period;
          auto it=std::lower_bound(a.peaks.begin()+i+1,a.peaks.end(),target-.12,[](const Peak& p,double v){return p.time<v;});
          double bestDistance=.12;const Peak* match=nullptr;
          for(;it!=a.peaks.end()&&it->time<=target+.12;++it){double d=std::abs(it->time-target);if(d<bestDistance){bestDistance=d;match=&*it;}}
          if(match&&a.peaks[i].strength>.15&&match->strength>.15)estimates.push_back((match->time-t)/beats);
        }
        if(estimates.size()>=6){auto mid=estimates.begin()+estimates.size()/2;std::nth_element(estimates.begin(),mid,estimates.end());if(std::abs(*mid-period)<.015){period=*mid;a.bpm=60/period;}}
        // Fit the phase to repeated onsets, with extra weight for bass drum anchors.
        auto weight=[](const Peak& p){return .35*p.strength+2.0*p.low+.25*p.mid;};
        double bestPhase=-1;
        for(double phase=0;phase<period;phase+=dt){double score=0;for(const auto& p:a.peaks){double d=std::remainder(p.time-phase,period);score+=weight(p)*std::exp(-d*d/(2*.028*.028));}if(score>bestPhase){bestPhase=score;a.phase=phase;}}
        // Robust weighted line fit to beat index; correct residual drift and phase.
        for(int pass=0;pass<3;++pass){double sw=0,sk=0,st=0,skk=0,skt=0;int n=0;
          for(const auto& p:a.peaks){double k=std::round((p.time-a.phase)/period),d=p.time-(a.phase+k*period);if(std::abs(d)>.065)continue;double w=weight(p)*std::exp(-d*d/(2*.035*.035));sw+=w;sk+=w*k;st+=w*p.time;skk+=w*k*k;skt+=w*k*p.time;++n;}
          double den=sw*skk-sk*sk;if(n<6||den<1e-8)break;double next=(sw*skt-sk*st)/den;if(std::abs(next-period)>.008||next<=0)break;double phase=(st-next*sk)/sw;if(!std::isfinite(phase))break;period=next;a.phase=std::fmod(phase,period);if(a.phase<0)a.phase+=period;a.bpm=60/period;
        }}
    trackBeats(a);
    if(stablePeriod>0){double ratio=(60/stablePeriod)/a.bpm;
      // Full-time is allowed when there is clear evidence of repeated beat attacks.
      if((ratio>.70&&ratio<1.45)||(ratio>1.90&&ratio<2.10&&stableConfidence>.52)){
        a.bpm=60/stablePeriod;a.phase=stablePhase;a.confidence=std::max(a.confidence,stableConfidence);a.beats.clear();
      }
    }
    if(modern&&consensus&&stablePeriod<=0)trackLiveChain(a);
    if(reworked){auto fit=chooseClock(a,a.bpm);auto old=pulseFit(a,a.bpm);
      // A global clock must beat the old result decisively and be coherent in every section.
      // Do not erase a validated variable-tempo map just to fit a mean BPM.
      double ratio=fit.bpm/std::max(1.,a.bpm);bool octave=std::abs(ratio-2)<.04||std::abs(ratio-.5)<.02;
      double coverage=0;if(octave&&ratio>1.9&&fit.bpm>0){double period=60/fit.bpm,mx=0;for(const auto& p:a.peaks)mx=std::max(mx,p.low+.25*p.mid);int first=(int)std::ceil((a.leadIn-fit.phase)/period),last=(int)std::floor((a.duration-fit.phase)/period);std::vector<bool> present((size_t)std::max(0,last-first+1));for(const auto& p:a.peaks){int k=(int)std::round((p.time-fit.phase)/period);if(k>=first&&k<=last&&std::abs(p.time-fit.phase-k*period)<.035&&p.low+.25*p.mid>mx*.15)present[k-first]=true;}if(!present.empty())coverage=double(std::count(present.begin(),present.end(),true))/present.size();}
      bool fullTime=octave&&ratio>1.9&&a.bpm<90&&(coverage>.72||(coverage>.65&&fit.score>old.score+.18))&&fit.score>=.44&&fit.score>old.score+.12&&fit.support>.32;
      if(((!octave&&fit.score>=.52)||fullTime)&&(fit.support>=.42||fullTime)&&fit.score>=old.score+.035&&
         (a.beats.empty()||fit.score>=.82)) {a.bpm=fit.bpm;a.phase=fit.phase;a.beats.clear();a.confidence=std::max(.5,fit.score);}
      else if(a.beats.empty()&&fit.score<.36)a.confidence=std::min(a.confidence,.14);
    }
    if(adaptiveV5)trackMultiband(a);
    // V6 rescue: section-local smoothed onset autocorrelation, independent of
    // the sparse peak clock. Runs only when the existing detector has failed.
    if(adaptiveV6 && modern && a.confidence<.08 && a.beats.empty() && a.duration>=8){
      const size_t stride=2; const double frame=dt*stride;
      std::vector<double> onset;onset.reserve(env.size()/stride);
      for(size_t i=0;i<env.size();i+=stride){double sum=0,w=0;for(int j=-4;j<=4;++j){auto k=(long long)i+j;if(k<0||k>=(long long)env.size())continue;double z=5-std::abs(j);sum+=z*(.65*env[k]+.35*pulse[k]);w+=z;}onset.push_back(sum/w);}
      const int maxLag=(int)std::ceil(4*60./55/frame)+2;
      std::array<std::vector<double>,4> corr;int valid=0;
      for(int s=0;s<4;++s){auto begin=onset.size()*s/4,end=onset.size()*(s+1)/4;auto& c=corr[s];c.assign(maxLag+1,0.);if(end-begin<(size_t)maxLag*2)continue;double mean=std::accumulate(onset.begin()+begin,onset.begin()+end,0.)/(end-begin);++valid;for(int lag=1;lag<=maxLag;++lag){double xy=0,xx=0,yy=0;for(size_t i=begin+lag;i<end;++i){double x=onset[i]-mean,y=onset[i-lag]-mean;xy+=x*y;xx+=x*x;yy+=y*y;}c[lag]=xy/std::max(1e-12,std::sqrt(xx*yy));}}
      auto at=[&](const std::vector<double>& c,double lag){int i=(int)lag;return i>=1&&i<maxLag?c[i]+(lag-i)*(c[i+1]-c[i]):0.;};
      auto score=[&](double bpm){double lag=60/(bpm*frame),sum=0;std::array<double,4> section{};size_t k=0;for(auto& c:corr){double q=.40*at(c,lag)+.30*at(c,2*lag)+.10*at(c,3*lag)+.20*at(c,4*lag);sum+=q;section[k++]=q;}std::sort(section.begin(),section.end());return adaptiveV7?.75*(sum/4)+.25*section[1]:sum/4;};
      double bpm=0,best=0;for(double b=55;b<=210;b+=.25){double q=score(b)-(adaptiveV7?0.:.018*std::abs(std::log2(b/130)));if(q>best){best=q;bpm=b;}}
      if(valid>=3&&best>.085&&bpm>0){double half=bpm/2,twice=bpm*2;if(!adaptiveV7){if(bpm<90&&twice<=210&&score(twice)>=score(bpm)*.83)bpm=twice;else if(bpm>175&&half>=55&&score(half)>=score(bpm)*.94)bpm=half;}
        if(adaptiveV7){
          std::vector<std::pair<double,double>> ranked;
          for(double b=55.25;b<210;b+=.25){double q=score(b);if(q>=score(b-.25)&&q>=score(b+.25)&&q>=best*.60)ranked.emplace_back(q,b);}
          std::sort(ranked.rbegin(),ranked.rend());
          for(auto [q,b]:ranked){if(std::abs(b/bpm-1)<.035)continue;bool distinct=true;for(double previous:a.tempoAlternatives)if(std::abs(b/previous-1)<.035)distinct=false;if(distinct)a.tempoAlternatives.push_back(b);if(a.tempoAlternatives.size()>=4)break;}
        }
        double period=60/bpm;double phase=0,strongest=-1;for(double f=0;f<period;f+=dt){double v=0;for(auto& p:a.peaks){double d=std::remainder(p.time-f,period);v+=(p.low+.45*p.mid+.1*p.strength)*std::exp(-d*d/(2*.028*.028));}if(v>strongest){strongest=v;phase=f;}}
        a.bpm=bpm;a.phase=adaptiveV7?fitAttackPhase(a,bpm):phase;a.confidence=std::clamp(best,.09,.35);trackMultiband(a);
      }
    }
    return a;
}
double roundedTempo(const Analysis& a){
 if(!std::isfinite(a.bpm)||a.bpm<20||a.bpm>400||a.confidence<.25)return a.bpm;
 const double rounded=std::round(a.bpm);if(std::abs(a.bpm-rounded)>.2000001||a.beats.size()<9)return a.bpm;
 // Require a stable measured beat map. Keep its timestamps unmodified.
 const double period=60./a.bpm;size_t stable=0;for(size_t i=1;i<a.beats.size();++i)if(std::abs((a.beats[i]-a.beats[i-1])/period-1.)<=.015)++stable;
 return stable>=.95*(a.beats.size()-1)?rounded:a.bpm;
}
void Session::reset(Analysis a){a_=std::move(a);State s;s.bpm=a_.bpm;s.phase=a_.phase;s.adaptive=a_.beats.size()>1;history_={s};cursor_=0;seen_.clear();rng_.seed(0xBA501u);}
void Session::commit(State s){history_.erase(history_.begin()+cursor_+1,history_.end());history_.push_back(std::move(s));if(history_.size()>501)history_.erase(history_.begin());cursor_=history_.size()-1;}
bool Session::undo(){if(!canUndo())return false;--cursor_;return true;}bool Session::redo(){if(!canRedo())return false;++cursor_;return true;}
void Session::restore(State s){s.bpm=std::clamp(std::isfinite(s.bpm)?s.bpm:120.,20.,400.);s.bank=std::clamp(s.bank,0,7);s.adaptive=s.adaptive&&a_.beats.size()>1;s.globalPitch=std::clamp(std::isfinite(s.globalPitch)?s.globalPitch:0.,-24.,24.);s.phase=std::isfinite(s.phase)?std::clamp(s.phase,-a_.duration,a_.duration):0; if((int)s.playback<0||(int)s.playback>3)s.playback=Playback::Continuous; if(s.chops.size()>1024)s.chops.resize(1024); for(auto& c:s.chops){c.start=std::clamp(std::isfinite(c.start)?c.start:0.,0.,a_.duration);c.end=std::clamp(std::isfinite(c.end)?c.end:c.start,c.start,a_.duration);c.gain=std::clamp(std::isfinite(c.gain)?c.gain:1.f,0.f,4.f);c.pitch=std::clamp(std::isfinite(c.pitch)?c.pitch:0.,-24.,24.);sanitizePad(c);}history_={std::move(s)};cursor_=0;seen_.clear();for(auto c:state().chops)if(c.end>c.start)seen_.push_back(c.start);std::sort(seen_.begin(),seen_.end());}
void Session::setGlobalPitch(double p){if(!std::isfinite(p))return;auto s=state();p=std::clamp(p,-24.,24.);if(s.globalPitch==p)return;s.globalPitch=p;commit(s);}
void Session::setPitch(int i,double p){auto s=state();if(i<0||i>=(int)s.chops.size()||!std::isfinite(p))return;p=std::clamp(p,-24.,24.);if(s.chops[i].pitch==p)return;s.chops[i].pitch=p;commit(s);}
void Session::resetGrid(){auto s=state();s.bpm=a_.bpm;s.phase=a_.phase;s.adaptive=a_.beats.size()>1;s.manualGrid=false;commit(s);}
void Session::setTempo(double b){if(!std::isfinite(b)||b<20||b>400)return;auto s=state();if(a_.attackAligned&&std::abs(s.bpm-b)>1e-7&&!a_.peaks.empty())s.phase=fitAttackPhase(a_,b);s.bpm=b;s.adaptive=false;s.manualGrid=true;commit(s);}void Session::setPhase(double p){if(!std::isfinite(p))return;auto s=state();s.phase=std::clamp(p,-a_.duration,a_.duration);s.adaptive=false;s.manualGrid=true;commit(s);}void Session::setBank(int b){auto s=state();s.bank=std::clamp(b,0,7);commit(s);}void Session::setSync(bool b){auto s=state();s.sync=b;commit(s);}void Session::setGate(bool b){setPlayback(b?Playback::SliceGate:Playback::OneShot);}
void Session::setPlayback(Playback mode){auto s=state();s.playback=mode;s.gate=mode==Playback::Gate||mode==Playback::SliceGate;commit(s);}
void Session::setMono(bool b){auto s=state();s.mono=b;commit(s);}
void Session::setSnap(bool b){auto s=state();s.snap=b;commit(s);}
void Session::toggleLock(int i){auto s=state();if(i<0||i>=(int)s.chops.size())return;s.chops[i].locked=!s.chops[i].locked;commit(s);}void Session::toggleReverse(int i){auto s=state();if(i<0||i>=(int)s.chops.size())return;s.chops[i].reverse=!s.chops[i].reverse;if(s.chops[i].reverse)s.chops[i].reverseSlice=true;commit(s);}
void Session::moveStart(int i,double t){auto s=state();if(i<0||i>=(int)s.chops.size()||s.chops[i].locked||!std::isfinite(t))return;auto& c=s.chops[i];if(c.end<=c.start||a_.duration<.015)return;double length=c.end-c.start;c.start=std::clamp(t,0.,a_.duration-.015);c.end=std::min(a_.duration,c.start+length);commit(s);}
bool planPadMove(const State& s,const std::vector<double>& beats,double duration,int i,double t,double step,Chop& result){
 if(i<0||i>=(int)s.chops.size()||!std::isfinite(t)||!std::isfinite(step)||!std::isfinite(duration)||duration<=0)return false;
 auto c=s.chops[(size_t)i];if(c.locked||c.end<=c.start)return false;
 if(step==0){const double length=c.end-c.start;if(length>duration||length<.015)return false;const double start=std::clamp(t,0.,duration-length);for(int j=0;j<(int)s.chops.size();++j)if(j!=i&&s.chops[j].end>s.chops[j].start&&std::abs(s.chops[j].start-start)<1e-6)return false;c.start=start;c.end=start+length;result=c;return true;}
 step=std::clamp(step,.0625,16.);const double length=beatIndex(c.end,s,beats)-beatIndex(c.start,s,beats);
 if(!std::isfinite(length)||length<=0)return false;
 const double lo=std::ceil(beatIndex(0,s,beats)/step-1e-9),hi=std::floor((beatIndex(duration,s,beats)-length)/step+1e-9);
 if(lo>hi)return false;
 const double b=std::clamp(std::round(beatIndex(std::clamp(t,0.,duration),s,beats)/step),lo,hi)*step;
 double start=beatTime(b,s,beats),end=beatTime(b+length,s,beats);
 if(!std::isfinite(start)||!std::isfinite(end)||start< -1e-7||end>duration+1e-7||end-start<.015)return false;
 start=std::max(0.,start);end=std::min(duration,end);
 for(int j=0;j<(int)s.chops.size();++j)if(j!=i&&s.chops[j].end>s.chops[j].start&&std::abs(s.chops[j].start-start)<1e-6)return false;
 c.start=start;c.end=end;result=c;return true;
}
bool Session::moveOnGrid(int i,double t,double step){auto s=state();Chop c;if(!planPadMove(s,a_.beats,a_.duration,i,t,step,c))return false;if(std::abs(c.start-s.chops[i].start)<1e-8&&std::abs(c.end-s.chops[i].end)<1e-8)return false;s.chops[i]=c;commit(std::move(s));return true;}
void Session::setRange(int i,double a,double b){auto s=state();if(i<0||i>=(int)s.chops.size()||s.chops[i].locked||!std::isfinite(a)||!std::isfinite(b))return;auto lo=std::clamp(std::min(a,b),0.,a_.duration),hi=std::clamp(std::max(a,b),0.,a_.duration);if(hi-lo<.015)return;auto& c=s.chops[i];c.start=lo;c.end=hi;c.customRange=true;c.reverseSlice=true;commit(std::move(s));}
// Merge only touching/overlapping source intervals in the same bank, never a gap.
static bool canMerge(const State& s,int a,int b){
 if(a==b||a<0||b<0||a/128!=b/128||!playablePad(s,a)||!playablePad(s,b))return false;
 const auto& x=s.chops[a];const auto& y=s.chops[b];
 return !x.locked&&!y.locked&&!x.reverse&&!y.reverse&&x.pitch==y.pitch&&x.gain==y.gain&&x.pan==y.pan&&x.attackMs==y.attackMs&&x.releaseMs==y.releaseMs&&x.stemMask==y.stemMask&&x.choke==y.choke&&std::max(x.start,y.start)<=std::min(x.end,y.end)+0.001;
}
int mergeNeighbour(const State& s,int pad,bool next){
 if(!playablePad(s,pad))return -1;
 int best=-1;const auto& x=s.chops[pad];
 for(int i=pad/128*128;i<std::min((int)s.chops.size(),pad/128*128+128);++i){
  if(!canMerge(s,pad,i))continue;const auto& y=s.chops[i];
  if(next?y.end<=x.end:y.start>=x.start)continue;
  if(best<0||(next?y.start<s.chops[best].start:y.end>s.chops[best].end))best=i;
 }
 return best;
}
bool Session::mergePads(int keep,int other){
 auto s=state();if(!canMerge(s,keep,other))return false;
 auto& x=s.chops[keep];const auto y=s.chops[other];
 x.start=std::min(x.start,y.start);x.end=std::max(x.end,y.end);x.customRange=true;x.reverseSlice=true;
 s.chops[other]=Chop{};commit(std::move(s));return true;
}
bool Session::splitPad(int pad,double time){
 auto s=state(); if(!playablePad(s,pad)||!std::isfinite(time))return false;
 const auto original=s.chops[pad]; if(original.locked||original.reverse||time-original.start<.015||original.end-time<.015)return false;
 const int begin=(pad/16)*16,end=begin+16; int free=-1;
 for(int i=begin;i<end;++i)if(i!=pad&&(i>=(int)s.chops.size()||(!playablePad(s,i)&&!s.chops[i].locked))){free=i;break;}
 if(free<0)return false;
 if(free>=(int)s.chops.size())s.chops.resize(free+1);
 auto left=original,right=original;left.end=time;right.start=time;left.customRange=right.customRange=true;left.reverseSlice=right.reverseSlice=true;
 s.chops[pad]=left;s.chops[free]=right;commit(std::move(s));return true;
}
bool Session::alignPadToAttack(int pad,double maxShift){
 auto s=state();if(!playablePad(s,pad)||s.chops[pad].locked||s.chops[pad].reverse||!std::isfinite(maxShift)||maxShift<=0)return false;
 auto& c=s.chops[pad];const double length=c.end-c.start;double best=c.start,dist=std::min(maxShift,.08);bool found=false;
 for(const auto& peak:a_.peaks){double d=std::abs(peak.time-c.start);if(std::isfinite(peak.time)&&peak.time>=0&&peak.time+length<=a_.duration&&d<dist){best=peak.time;dist=d;found=true;}}
 if(!found||std::abs(best-c.start)<1e-9)return false;
 c.start=best;c.end=best+length;c.customRange=true;c.reverseSlice=true;commit(std::move(s));return true;
}
void sanitizePad(Chop& c){
 c.pan=std::clamp(std::isfinite(c.pan)?c.pan:0.f,-1.f,1.f);
 auto ms=[](double v){return std::isfinite(v)&&v>=0?std::clamp(v,0.,500.): -1.;};
 c.attackMs=ms(c.attackMs);c.releaseMs=ms(c.releaseMs);c.stemMask=std::clamp(c.stemMask,-1,15);c.choke=std::clamp(c.choke,0,8);
 c.gain=std::clamp(std::isfinite(c.gain)?c.gain:1.f,0.f,4.f);c.pitch=std::clamp(std::isfinite(c.pitch)?c.pitch:0.,-24.,24.);
}
bool Session::setPadSettings(int pad,const Chop& settings){
 auto s=state();if(!playablePad(s,pad)||s.chops[pad].locked)return false;auto& c=s.chops[pad];
 c.gain=settings.gain;c.pitch=settings.pitch;c.pan=settings.pan;c.attackMs=settings.attackMs;c.releaseMs=settings.releaseMs;c.stemMask=settings.stemMask;c.choke=settings.choke;sanitizePad(c);commit(std::move(s));return true;
}
bool zeroCrossing(Chop& c,const float* l,const float* r,int n,double sr){
 if(!l||n<2||!std::isfinite(sr)||sr<=0||c.locked||!std::isfinite(c.start)||!std::isfinite(c.end)||c.end<=c.start)return false;if(!r)r=l;
 const int radius=std::clamp((int)std::round(sr*.003),1,4096);
 auto nearest=[&](double t){int at=(int)std::clamp(std::round(t*sr),0.,double(n));if(at==0||at==n)return at;int best=at;double bestScore=1e30;for(int i=std::max(1,at-radius);i<=std::min(n-1,at+radius);++i){bool cross=(l[i]>=0)!=(l[i-1]>=0)||(r[i]>=0)!=(r[i-1]>=0);if(!cross)continue;double score=std::abs(l[i])+std::abs(r[i])+.10*std::abs(i-at)/radius;if(score<bestScore){bestScore=score;best=i;}}return best;};
 double a=nearest(c.start)/sr,b=nearest(c.end)/sr;if(b-a<.015)return false;if(a==c.start&&b==c.end)return false;c.start=a;c.end=b;return true;
}
float normalizedPadGain(const Chop& c,const float* l,const float* r,int n,double sr,float target){
 if(!l||n<=0||!std::isfinite(sr)||sr<=0||!std::isfinite(c.start)||!std::isfinite(c.end)||!std::isfinite(target))return c.gain;if(!r)r=l;
 int a=(int)std::clamp(std::floor(c.start*sr),0.,double(n)),b=(int)std::clamp(std::ceil(c.end*sr),0.,double(n));float peak=0;for(int i=a;i<b;++i)peak=std::max({peak,std::abs(l[i]),std::abs(r[i])});return peak>1e-5f?std::clamp(target/peak,0.f,4.f):c.gain;
}
KeyEstimate estimateKey(const float* l,const float* r,int n,double sr){
 if(!l||n<1000||!std::isfinite(sr)||sr<8000)return {};if(!r)r=l;
 // Bounded, distributed windows. Goertzel chroma, not a neural classifier.
 int stride=std::max(1,(int)(sr/8000)),size=std::min(n/stride,4096);if(size<512)return {};double fs=sr/stride;std::array<double,12> chroma{};std::vector<double> frame(size);constexpr double pi=3.141592653589793;
 int windows=std::min(24,std::max(1,n/(size*stride)));for(int w=0;w<windows;++w){int at=windows==1?0:(int)((long long)(n-size*stride)*w/(windows-1));double energy=0;for(int i=0;i<size;++i){double v=(l[at+i*stride]+r[at+i*stride])*.5;energy+=v*v;frame[i]=v*(.5-.5*std::cos(2*pi*i/(size-1)));}if(energy<1e-7)continue;std::array<double,12> local{};for(int note=36;note<=83;++note){double f=440*std::pow(2.,(note-69)/12.);if(f>=fs*.45)continue;double coeff=2*std::cos(2*pi*f/fs),q1=0,q2=0;for(double x:frame){double q=x+coeff*q1-q2;q2=q1;q1=q;}local[note%12]+=std::sqrt(std::max(0.,q1*q1+q2*q2-coeff*q1*q2));}double total=std::accumulate(local.begin(),local.end(),0.);if(total>0)for(int k=0;k<12;++k)chroma[k]+=local[k]/total;}
 const double major[]={6.35,2.23,3.48,2.33,4.38,4.09,2.52,5.19,2.39,3.66,2.29,2.88},minor[]={6.33,2.68,3.52,5.38,2.60,3.53,2.54,4.75,3.98,2.69,3.34,3.17};double mean=std::accumulate(chroma.begin(),chroma.end(),0.)/12,energy=0;for(auto& v:chroma){v-=mean;energy+=v*v;}if(energy<1e-8)return {};double best=-2,second=-2;KeyEstimate result;for(int m=0;m<2;++m){auto* p=m?minor:major;double pm=std::accumulate(p,p+12,0.)/12;for(int k=0;k<12;++k){double xy=0,yy=0;for(int j=0;j<12;++j){double y=p[j]-pm;xy+=chroma[(k+j)%12]*y;yy+=y*y;}double score=xy/std::sqrt(energy*yy);if(score>best){second=best;best=score;result.root=k;result.minor=m!=0;}else second=std::max(second,score);}}result.confidence=std::max(0.,best-second);return result;
}
Result Session::findLoops(int count,int bars,int page){
 Result r;auto s=state();if(a_.duration<=0||(!s.manualGrid&&a_.confidence<.20)){r.message="Correct BPM / first beat before finding loops";return r;}bars=std::clamp(bars,1,8);count=std::clamp(count,1,16);double beats=bars*4.;int start=s.bank*128+std::clamp(page,0,7)*16;auto next=s; if((int)next.chops.size()<start+count)next.chops.resize(start+count);
 // Phase is the existing grid origin. This is a 4/4 candidate generator, not a downbeat classifier.
 long long first=(long long)std::ceil(beatIndex(0,s,a_.beats)/4.);struct Loop{double a,b,score;};std::vector<Loop> candidates;
 auto strength=[&](double t){double best=0;auto it=std::lower_bound(a_.peaks.begin(),a_.peaks.end(),t-.08,[](const Peak& p,double x){return p.time<x;});for(;it!=a_.peaks.end()&&it->time<=t+.08;++it)best=std::max(best,(it->strength+it->low)*std::exp(-std::abs(it->time-t)*20));return best;};
 for(long long k=first;k<first+10000;++k){double a=beatTime(k*4.,s,a_.beats),b=beatTime(k*4.+beats,s,a_.beats);if(b>a_.duration+1e-8)break;if(a<0||b-a<.015)continue;bool overlaps=false;for(const auto& c:s.chops)if(c.locked&&std::max(c.start,a)<std::min(c.end,b)-1e-6){overlaps=true;break;}if(overlaps)continue;double x=strength(a),y=strength(b);candidates.push_back({a,b,x+y-std::abs(x-y)*.5});}
 std::stable_sort(candidates.begin(),candidates.end(),[](const Loop& a,const Loop& b){return a.score>b.score;});std::vector<Loop> chosen;int available=0;for(int i=0;i<count;++i)if(!next.chops[start+i].locked)++available;
 for(const auto& loop:candidates){if((int)chosen.size()>=available)break;if(std::none_of(chosen.begin(),chosen.end(),[&](const Loop& old){return std::max(old.a,loop.a)<std::min(old.b,loop.b)-1e-6;}))chosen.push_back(loop);}
 std::sort(chosen.begin(),chosen.end(),[](const Loop& a,const Loop& b){return a.a<b.a;});int slot=0;for(const auto& loop:chosen){while(slot<count&&next.chops[start+slot].locked)++slot;if(slot>=count)break;auto& c=next.chops[start+slot++];c={loop.a,loop.b,false,false,1};c.customRange=true;c.reverseSlice=true;++r.changed;}
 if(r.changed)commit(std::move(next));r.message=r.changed?"4/4 loop candidates ready":"No full loop fits";return r;
}
void Session::clearRange(int i){auto s=state();if(i<0||i>=(int)s.chops.size()||s.chops[i].locked||!s.chops[i].customRange)return;s.chops[i].customRange=false;commit(std::move(s));}
Result Session::generate(Mode mode,int count,double step,double variation,double from,double to){
    Result r; if(a_.duration<.03){r.message="No usable audio";return r;} if(!std::isfinite(step)||!std::isfinite(variation)||!std::isfinite(from)||!std::isfinite(to)){r.message="Invalid parameters";return r;}
    if((mode==Mode::Find||mode==Mode::Transient)&&a_.peaks.empty()){r.exhausted=true;r.message="No rhythmic attacks detected; try Slicer or adjust source";return r;}
    auto s=state();count=std::clamp(count,1,1024);step=std::clamp(step,.0625,16.);variation=std::clamp(variation,0.,1.);from=std::clamp(from,0.,a_.duration);to=to<0?a_.duration:std::clamp(to,0.,a_.duration);if(to-from<.03){r.message="Region too short";return r;}
    if(a_.attackAligned&&mode==Mode::Find&&a_.confidence<=0&&!s.manualGrid){r.exhausted=true;r.message="Tempo not detected; set BPM manually before FIND";return r;}
    if(from==0&&a_.leadIn>.035)from=std::max(0.,a_.leadIn-.025);
    double interval=60/s.bpm*step;const double eps=std::min(.025,interval*.35);const bool align=a_.attackAligned&&(mode==Mode::Find||mode==Mode::Transient);const double attackTolerance=std::min(s.manualGrid?.060:.035,interval*.18);struct Candidate{double t,score;bool fresh,current;};std::vector<double> active;for(auto c:s.chops)if(c.end>c.start)active.push_back(c.start);std::sort(active.begin(),active.end());std::vector<Candidate> candidates;
    // Automatic modes always use the source beat grid, regardless of manual SNAP.
    // A locked off-grid cue cannot be moved silently; ask the user to unlock it.
    for(const auto& c:s.chops)if(c.locked&&c.end>c.start&&std::abs(c.start-snapGrid(c.start,s,a_.beats,step))>(align?attackTolerance+1e-7:1e-7)){r.message="Unlock off-grid pads or restore their grid";return r;}
    auto add=[&](double t,double strength){if(t<from||t>=to-.015)return;bool fresh=!containsNear(seen_,t,eps);candidates.push_back({t,strength,fresh,containsNear(active,t,eps)});};
    // Calculate every point from its integer grid index; never clamp to a region boundary.
    const auto first=(long long)std::ceil(beatIndex(from,s,a_.beats)/step-1e-10);
    for(long long k=first;;++k){
        const double t=beatTime(double(k)*step,s,a_.beats);
        if(t>=to-.015)break;
        if(t<from)continue;
        // FIND never proposes a truncated rhythmic slice.
        if(mode==Mode::Find && beatTime(double(k)*step+step,s,a_.beats)>to+1e-9)break;
        const double radius=std::min(.10,interval*.48);
        double salience=0,attack=t;
        auto it=std::lower_bound(a_.peaks.begin(),a_.peaks.end(),t-radius,[](const Peak& p,double v){return p.time<v;});
        for(;it!=a_.peaks.end()&&it->time<=t+radius;++it){
            if(mode==Mode::Transient&&std::abs(snapGrid(it->time,s,a_.beats,step)-t)>1e-7)continue;
            // Prefer onsets just after the grid line; avoid clipping an attack already in progress.
            const double offset=it->time-t;double penalty=std::exp(-std::abs(offset)*(offset<-.012?45:18));
            const double strength=(it->strength+.65*it->low+.25*it->mid)*penalty;
            if(align&&std::abs(offset)>attackTolerance)continue;
            if(strength>salience){salience=strength;attack=it->time;}
        }
        if(align){
            // Keep only a measured attack close enough to the grid. Preserve the exact
            // musical duration from its fractional beat position; never clip a full slice.
            if(salience>=.045&&attack>=from&&beatTime(beatIndex(attack,s,a_.beats)+step,s,a_.beats)<=to+1e-9)add(attack,salience);
        }else if((mode==Mode::Find||mode==Mode::Transient)?salience>=.045:true)add(t,salience);
    }
    std::vector<Chop> result(std::max(count,(int)s.chops.size()));std::vector<bool> fixed(result.size(),false);int target=count;
    for(size_t i=0;i<s.chops.size();++i)if(s.chops[i].locked){result[i]=s.chops[i];fixed[i]=true;target=std::max(target,(int)i+1);}
    result.resize(target);fixed.resize(target);auto collides=[&](double t){for(size_t i=0;i<result.size();++i)if(fixed[i]&&near(result[i].start,t,eps))return true;return false;};
    candidates.erase(std::remove_if(candidates.begin(),candidates.end(),[&](auto c){return collides(c.t);}),candidates.end());
    // For whole-beat FIND cuts, favour a common metrical position in 4/4.
    // This is a relative phase grouping, not a certified downbeat detector.
    // Fall back to two phases or the original pool if the region is sparse.
    if(mode==Mode::Find && step>=1 && std::abs(step-std::round(step))<1e-9){
        const size_t required=std::count(fixed.begin(),fixed.end(),false);
        auto phaseOf=[&](double t,int cycle){auto b=(long long)std::llround(beatIndex(t,s,a_.beats));return int((b%cycle+cycle)%cycle);};
        for(int cycle:{4,2}){
            std::array<size_t,4> counts{};std::array<double,4> scores{};int lockedPhase=-1;bool compatible=true;
            for(size_t i=0;i<result.size();++i)if(fixed[i]&&result[i].end>result[i].start){int ph=phaseOf(result[i].start,cycle);if(lockedPhase>=0&&lockedPhase!=ph)compatible=false;lockedPhase=ph;}
            if(!compatible||required==0){if(align&&!compatible){r.exhausted=true;r.message="Locked pads have different beat phases; unlock to regenerate";return r;}continue;}
            for(const auto& c:candidates){int ph=phaseOf(c.t,cycle);++counts[ph];scores[ph]+=c.score;}
            int best=-1;double bestScore=-1;
            for(int ph=0;ph<cycle;++ph)if(counts[ph]>=required&&(lockedPhase<0||ph==lockedPhase)){
                double mean=scores[ph]/counts[ph];if(mean>bestScore){bestScore=mean;best=ph;}}
            // V7 prioritises phase consistency even when this leaves fewer pads filled.
            // For a sparse region prefer the largest compatible phase pool, not arbitrary offbeats.
            if(best<0&&align&&(!s.manualGrid||cycle==2)){for(int ph=0;ph<cycle;++ph)if(counts[ph]>0&&(lockedPhase<0||ph==lockedPhase)){double mean=scores[ph]/counts[ph];if(best<0||counts[ph]>counts[best]||(counts[ph]==counts[best]&&mean>bestScore)){best=ph;bestScore=mean;}}}
            if(best>=0){candidates.erase(std::remove_if(candidates.begin(),candidates.end(),[&](const Candidate& c){return phaseOf(c.t,cycle)!=best;}),candidates.end());break;}
            if(align&&(!s.manualGrid||cycle==2)){candidates.clear();break;}
        }
    }
    std::uniform_real_distribution<double> noise(0,1);for(auto& c:candidates){if(mode==Mode::Random)c.score=noise(rng_);else if(mode!=Mode::Slicer)c.score=c.score*(1-variation*.22)+noise(rng_)*variation*.12;}
    std::stable_sort(candidates.begin(),candidates.end(),[&](auto x,auto y){if(mode!=Mode::Slicer&&x.fresh!=y.fresh)return x.fresh>y.fresh;if(mode==Mode::Slicer)return x.t<y.t;if(x.current!=y.current)return !x.current;return x.score>y.score;});
    size_t needed=std::count(fixed.begin(),fixed.end(),false);size_t fresh=std::count_if(candidates.begin(),candidates.end(),[](auto c){return c.fresh;});r.exhausted=mode!=Mode::Slicer&&fresh<needed;
    std::vector<double> chosen;for(auto c:candidates){if(chosen.size()>=needed)break;if(std::none_of(chosen.begin(),chosen.end(),[&](double t){return near(t,c.t,eps);}))chosen.push_back(c.t);}std::sort(chosen.begin(),chosen.end());
    if(chosen.empty()&&needed){r.message="No eligible new points";r.exhausted=true;return r;}
    size_t k=0;for(size_t i=0;i<result.size();++i)if(!fixed[i]&&k<chosen.size()){double t=chosen[k++];double end=std::min(to,beatTime(beatIndex(t,s,a_.beats)+step,s,a_.beats));result[i]={t,end,false,false,1};fixed[i]=true;if(i>=s.chops.size()||!near(t,s.chops[i].start,eps))++r.changed;if(!containsNear(seen_,t,eps))seen_.insert(std::lower_bound(seen_.begin(),seen_.end(),t),t);}
    // Preserve pad indices if a locked high pad leaves holes; zero-length holes are silent.
    while(!result.empty()&&!fixed.back()){result.pop_back();fixed.pop_back();}
    if(result.empty()){r.message="No cuts";return r;}s.chops=std::move(result);commit(s);r.message=chosen.size()<needed?"Not enough musical grid points; fewer pads filled":r.exhausted?"Pool partly exhausted; some points reused":"Cuts ready";return r;
}
void Player::reset(){voices_={};last_=-1;}
void Player::trigger(int note,float velocity,const Chop& c,double sr,double out,double speed,double duration,Playback mode,bool mono,bool preservePitch,const std::vector<double>* map,double hostBpm){if(c.end<=c.start||sr<=0||out<=0||speed<=0||!std::isfinite(speed))return;
 if(mono)stopAll();
 if(c.choke>0)for(auto& old:voices_)if(old.active&&!old.releasing&&old.choke==c.choke){old.releasing=true;old.releaseLeft=old.releaseSamples;}
 int v=-1;for(int i=0;i<(int)voices_.size();++i)if(!voices_[i].active){v=i;break;}if(v<0)v=(last_+1)%voices_.size();auto& x=voices_[v];x={};x.active=true;x.note=note;x.start=c.start*sr;x.end=c.end*sr;x.reverse=c.reverse;x.pos=c.reverse?std::max(x.start,x.end-1):x.start;
 x.gate=mode==Playback::Gate||mode==Playback::SliceGate;
 if(!c.customRange&&!(c.reverse&&c.reverseSlice)&&(mode==Playback::Continuous||mode==Playback::Gate)&&duration>0){if(c.reverse)x.start=0;else x.end=std::max(x.end,duration*sr);}
 x.step=sr/out*speed*(c.reverse?-1:1);x.pitchStep=sr/out*std::pow(2.,std::clamp(std::isfinite(c.pitch)?c.pitch:0.,-24.,24.)/12.)*(c.reverse?-1:1);x.stretch=preservePitch&&std::abs(x.step-x.pitchStep)>1e-7;
 if(map&&map->size()>1&&hostBpm>0&&std::isfinite(hostBpm)){State mapped;mapped.adaptive=true;x.map=map;x.sourceRate=sr;x.beat=beatIndex(x.pos/sr,mapped,*map);x.beatStep=hostBpm/(60*out)*(c.reverse?-1:1);x.segment=mapSegment(x.beat,map->size());x.step=x.beatStep*((*map)[x.segment+1]-(*map)[x.segment])*sr;x.stretch=preservePitch;}x.hop=std::clamp((int)std::round(out*.025),32,8192);x.grain=x.pos;x.previous=x.pos;x.gain=c.gain;x.velocity=velocity;x.pan=std::clamp(c.pan,-1.f,1.f);x.attackSamples=c.attackMs<0?64:std::max(1,(int)std::round(out*c.attackMs/1000));x.endFade=c.releaseMs<0?64:std::max(1,(int)std::round(out*c.releaseMs/1000));x.releaseSamples=c.releaseMs<0?128:x.endFade;x.stemMask=c.stemMask;x.choke=c.choke;last_=v;}
void Player::off(int note){for(auto& v:voices_)if(v.active&&v.gate&&v.note==note&&!v.releasing){v.releasing=true;v.releaseLeft=v.releaseSamples;}}
void Player::stopAll(){for(auto& v:voices_)if(v.active&&!v.releasing){v.releasing=true;v.releaseLeft=v.releaseSamples;}}
// Stereo-linked overlap-add: output time follows step, local grain slope follows pitchStep.
// A bounded correlation search aligns successive overlapping grains to reduce combing.
static float readAt(const float* x,int len,double p,double lo,double hi){
 if(p<lo||p>=hi||p<0||p>=len)return 0;int j=(int)p;int k=std::min(j+1,len-1);if(k>=hi)k=j;return x[j]+(x[k]-x[j])*(float)(p-j);
}
// Fixed, shared polyphase low-pass table. Initialised by Player construction,
// outside processBlock. Fractional reads use a windowed sinc rather than linear interpolation.
namespace {
constexpr int taps=16, phases=128;
constexpr std::array<double,12> cutoffs{{1.,.9,.8,.7,.6,.5,.4,.333333,.25,.2,.166667,.125}};
struct PitchTable {
 std::array<std::array<std::array<float,taps>,phases+1>,cutoffs.size()> weights{};
 PitchTable(){ constexpr double pi=3.14159265358979323846; for(size_t b=0;b<cutoffs.size();++b)for(int f=0;f<=phases;++f){double sum=0;for(int j=0;j<taps;++j){double d=j-(taps/2-1)-double(f)/phases;double z=pi*d*cutoffs[b];double sinc=std::abs(z)<1e-10?1.:std::sin(z)/z;double w=std::abs(d)>=taps/2?0.:.42+.5*std::cos(pi*d/(taps/2))+.08*std::cos(2*pi*d/(taps/2));weights[b][f][j]=(float)(sinc*w*cutoffs[b]);sum+=weights[b][f][j];}for(auto& w:weights[b][f])w=(float)(w/sum);}}
};
const PitchTable& pitchTable(){static const PitchTable table;return table;}
int filterBand(double step){double c=1./std::max(1.,std::abs(step));for(int k=0;k<(int)cutoffs.size();++k)if(cutoffs[k]<=c+1e-8)return k;return (int)cutoffs.size()-1;}
void readStereoHQ(const float* l,const float* r,int len,double p,double lo,double hi,int band,float& a,float& b){
 a=b=0;if(p<lo||p>=hi||p<0||p>=len)return;int base=(int)p;double fraction=p-base;
 if(band==0&&fraction<1e-9){a=l[base];b=r[base];return;}
 int phase=std::clamp((int)std::round(fraction*phases),0,phases);const auto& w=pitchTable().weights[band][phase];int first=base-(taps/2-1);
 // Edge extension is local to this cue, so no sample from another cue leaks in.
 int begin=std::max(0,(int)std::ceil(lo)),end=std::min(len-1,(int)std::ceil(hi)-1);if(end<begin)return;
 if(first>=begin&&first+taps-1<=end){for(int j=0;j<taps;++j){a+=l[first+j]*w[j];b+=r[first+j]*w[j];}}
 else for(int j=0;j<taps;++j){int k=std::clamp(first+j,begin,end);a+=l[k]*w[j];b+=r[k]*w[j];}
}
}
Player::Player(){(void)pitchTable();}
static double alignGrain(const Voice& v,const float* l,const float* r,int len){
 const double expected=v.pos, tail=v.grain+v.hop*v.pitchStep;
 // Search about 12 ms of source material, using the existing overlap as reference.
 const double search=std::abs(v.pitchStep)*v.hop*.5; const int stride=std::max(1,v.hop/48);
 // The overlap reference is identical for every search candidate. Compute it once.
 // hop/stride yields at most 95 reference samples; no heap allocation.
 std::array<double,96> referenceL{},referenceR{};int used=0;double xx=0;
 for(int j=0;j<v.hop;j+=stride){double a=readAt(l,len,tail+j*v.pitchStep,v.start,v.end),b=readAt(r,len,tail+j*v.pitchStep,v.start,v.end);referenceL[used]=a;referenceR[used++]=b;xx+=a*a+b*b;}
 double best=expected,bestScore=-1e30;
 auto consider=[&](double candidate){if(candidate<v.start||candidate>=v.end||candidate<0||candidate>=len)return;double xy=0,yy=0;int k=0;for(int j=0;j<v.hop;j+=stride){double a=readAt(l,len,candidate+j*v.pitchStep,v.start,v.end),b=readAt(r,len,candidate+j*v.pitchStep,v.start,v.end);xy+=referenceL[k]*a+referenceR[k]*b;++k;yy+=a*a+b*b;}double score=xy/std::sqrt(xx*yy+1e-16)-.015*std::abs(candidate-expected)/std::max(1.,search);if(score>bestScore){bestScore=score;best=candidate;}};
 double coarse=std::max(1.,search/24);for(int k=-24;k<=24;++k)consider(expected+k*coarse);double center=best;for(int k=-8;k<=8;++k)consider(center+k*coarse/8);return best;
}
float sanitizeStemLevel(float v){return std::isfinite(v)?std::clamp(v,0.f,1.5f):1.f;}
void Player::render(const float* l,const float* r,int len,float* ol,float* or_,int n,const StemMix* stems,int rampSamples){
 if(!l||len<2||n<=0)return;if(!r)r=l;
 // Preserve the exact original at unity; otherwise use a weighted sum of stems.
 std::array<float,5> desired{{1,0,0,0,0}};
 if(stems){bool unity=(stems->mask&15)==15;for(int k=0;k<4;++k){desired[k+1]=(stems->mask&(1<<k))?sanitizeStemLevel(stems->levels[k]):0.f;unity=unity&&desired[k+1]==1.f;}
  if(unity)desired={{1,0,0,0,0}};else desired[0]=0.f;
 }else {mixCurrent_=mixTarget_=desired;mixRemaining_=0;}
 if(!mixInitialized_){mixCurrent_=mixTarget_=desired;mixRemaining_=0;mixInitialized_=true;}
 if(desired!=mixTarget_){mixTarget_=desired;mixRemaining_=std::max(1,rampSamples);}
 const int ramp=mixRemaining_;std::array<float,5> slope{};if(ramp>0)for(int k=0;k<5;++k)slope[k]=(mixTarget_[k]-mixCurrent_[k])/ramp;
 auto weightsAt=[&](int i){if(i>=ramp)return mixTarget_;auto w=mixCurrent_;for(int k=0;k<5;++k)w[k]+=slope[k]*(i+1);return w;};
 auto mixedRead=[&](double p,double lo,double hi,int band,const std::array<float,5>& w,float& a,float& b){
  if(w[0]==1.f&&w[1]==0.f&&w[2]==0.f&&w[3]==0.f&&w[4]==0.f){readStereoHQ(l,r,len,p,lo,hi,band,a,b);return;}
  a=b=0;if(w[0]!=0){readStereoHQ(l,r,len,p,lo,hi,band,a,b);a*=w[0];b*=w[0];}
  if(stems)for(int k=0;k<4;++k)if(w[k+1]!=0&&stems->left[k]&&stems->right[k]){float x,y;readStereoHQ(stems->left[k],stems->right[k],len,p,lo,hi,band,x,y);a+=x*w[k+1];b+=y*w[k+1];}
 };
 for(auto& v:voices_){if(!v.active)continue;for(int i=0;i<n;++i){if(v.pos<v.start||v.pos>=v.end||v.pos<0||v.pos>=len){v.active=false;break;}
 float left=0,right=0;auto weights=weightsAt(i);if(stems&&v.stemMask>=0){bool unity=v.stemMask==15;for(int k=0;k<4;++k){weights[k+1]=(v.stemMask&(1<<k))?sanitizeStemLevel(stems->levels[k]):0.f;unity=unity&&weights[k+1]==1.f;}weights[0]=0.f;if(unity)weights={{1,0,0,0,0}};}
 if(!v.stretch){mixedRead(v.pos,v.start,v.end,filterBand(v.step),weights,left,right);}
 else {if(v.grainAge>=v.hop){double next=alignGrain(v,l,r,len);v.previous=v.grain+v.hop*v.pitchStep;v.grain=next;v.grainAge=0;}
  double p=v.grain+v.grainAge*v.pitchStep;int band=filterBand(v.pitchStep);mixedRead(p,v.start,v.end,band,weights,left,right);
  if(v.age>=v.hop){double q=v.previous+v.grainAge*v.pitchStep;float w=.5f-.5f*std::cos(3.141592653589793*v.grainAge/v.hop);float a,b;mixedRead(q,v.start,v.end,band,weights,a,b);left=a*(1-w)+left*w;right=b*(1-w)+right*w;}++v.grainAge;
 }
 float fade=std::min(1.f,(v.age+1)/float(v.attackSamples));double remain=v.reverse?v.pos-v.start:v.end-v.pos;fade*=std::min(1.,std::max(0.,remain/(std::abs(v.step)*v.endFade)));if(v.releasing)fade*=v.releaseLeft/float(v.releaseSamples);float g=v.gain*v.velocity*fade;ol[i]+=left*g*(1.f-std::max(0.f,v.pan));if(or_)or_[i]+=right*g*(1.f+std::min(0.f,v.pan));if(v.map){v.beat+=v.beatStep;const auto& m=*v.map;size_t i=mapSegment(v.beat,m.size());if(i!=v.segment){v.segment=i;v.step=v.beatStep*(m[i+1]-m[i])*v.sourceRate;}v.pos=mappedTime(v.beat,m,i)*v.sourceRate;}else v.pos+=v.step;++v.age;if(v.releasing&&--v.releaseLeft<=0){v.active=false;break;}
 }}
 if(ramp>0){int advance=std::min(n,ramp);if(advance==ramp)mixCurrent_=mixTarget_;else for(int k=0;k<5;++k)mixCurrent_[k]+=slope[k]*advance;mixRemaining_-=advance;}
}
double Player::positionSeconds(double sr)const{return last_>=0&&sr>0?std::clamp(voices_[last_].pos,voices_[last_].start,voices_[last_].end)/sr:-1;}
}
