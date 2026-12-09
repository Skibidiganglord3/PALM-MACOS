#include "Dsp.h"
#include <iostream>
#include <random>
int main(){using namespace ba_stems; FFT f; std::vector<float>x(L),s(2*F*T),y(L);std::mt19937 r(42);for(auto&v:x)v=std::uniform_real_distribution<float>(-.5,.5)(r);f.spec(x.data(),s.data());f.inverse(s.data(),y.data());double mse=0,den=0;for(int i=4096;i<L-4096;i++){mse+=(x[i]-y[i])*(x[i]-y[i]);den+=x[i]*x[i];}double snr=10*std::log10(den/mse);std::cout<<"STFT/ISTFT interior SNR "<<snr<<" dB (Nyquist omitted)\n";if(snr<28)return 1;
 // On a bin-centered sinusoid check correct unitary scaling and reconstruction.
 for(int i=0;i<L;i++)x[i]=float(.4*std::sin(2*pi*32*i/N));f.spec(x.data(),s.data());float magnitude=std::hypot(s[32*T+50],s[(F+32)*T+50]);if(std::abs(magnitude-6.4f)>1e-3f)return 2;f.inverse(s.data(),y.data());double maxErr=0;for(int i=4096;i<L-4096;i++)maxErr=std::max(maxErr,double(std::abs(x[i]-y[i])));std::cout<<"Sinusoid reconstruction max error "<<maxErr<<"\n";if(maxErr>1e-4)return 3;
 // Two consecutive chunks must have positive complementary overlap weights.
 constexpr int overlap=L/4,step=L-overlap;for(int i=0;i<overlap;i++){float a=fade(step+i,L,overlap,false,true),b=fade(i,L,overlap,true,false);if(a<=0||b<=0||std::abs(a+b-1)>1e-6f)return 4;}std::cout<<"PASS DSP and complementary overlap\n";}
