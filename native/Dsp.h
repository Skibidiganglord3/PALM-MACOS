#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>
#include <stdexcept>
namespace ba_stems {
constexpr int N=4096,H=1024,F=2048,T=336,L=343980,P=1536,PL=T*H+2*P;
constexpr double pi=3.14159265358979323846;
using C=std::complex<float>;
inline int reflect(int i,int n){while(i<0||i>=n)i=i<0?-i:2*n-2-i;return i;}
struct FFT {
 std::vector<C> roots; std::vector<float> w, inverseNorm;std::vector<int> rev;
 FFT():roots(N),w(N),inverseNorm(PL+N),rev(N){for(int i=1,j=0;i<N;i++){int b=N>>1;for(;j&b;b>>=1)j^=b;j^=b;rev[i]=j;}for(int i=0;i<N;i++){roots[i]=C(std::cos(-2*pi*i/N),std::sin(-2*pi*i/N));w[i]=float(.5-.5*std::cos(2*pi*i/N));}for(int t=-2;t<T+2;t++)for(int j=0;j<N;j++)inverseNorm[(t+2)*H+j]+=w[j]*w[j];}
 void transform(std::vector<C>& x,bool inv) const {for(int i=1;i<N;i++)if(i<rev[i])std::swap(x[i],x[rev[i]]);for(int n=2;n<=N;n*=2)for(int i=0;i<N;i+=n)for(int j=0;j<n/2;j++){auto r=roots[j*N/n];if(inv)r=std::conj(r);auto u=x[i+j],v=x[i+j+n/2]*r;x[i+j]=u+v;x[i+j+n/2]=u-v;}for(auto& v:x)v*=1.f/64.f;}
 void spec(const float* x,float* y) const {std::vector<C> b(N);for(int t=0;t<T;t++){for(int j=0;j<N;j++){int k=reflect(t*H+j,PL);b[j]=x[reflect(k-P,L)]*w[j];}transform(b,false);for(int f=0;f<F;f++){y[f*T+t]=b[f].real();y[(F+f)*T+t]=b[f].imag();}}}
 // Retained frames begin at padded offset zero. The two zero frames at either end
 // participate in ISTFT's window normalization, exactly as upstream.
 void inverse(const float* y,float* out) const {std::vector<C> b(N);std::vector<float> sum(PL+N);for(int t=-2;t<T+2;t++){int off=(t+2)*H;std::fill(b.begin(),b.end(),C{});if(t>=0&&t<T){for(int f=0;f<F;f++)b[f]=C(y[f*T+t],y[(F+f)*T+t]);for(int f=1;f<F;f++)b[N-f]=std::conj(b[f]);b[0]=C(b[0].real(),0);transform(b,true);}for(int j=0;j<N;j++){sum[off+j]+=b[j].real()*w[j];}}for(int i=0;i<L;i++){int k=i+P+2*H;out[i]=sum[k]/std::max(inverseNorm[k],1e-8f);}}
};
inline float fade(int i,int length,int overlap,bool left,bool right){float w=1.f;if(left&&i<overlap)w=std::min(w,float(i+1)/(overlap+1));if(right&&i>=length-overlap)w=std::min(w,float(length-i)/(overlap+1));return w;}
}
