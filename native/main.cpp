#include "Dsp.h"
#include "WavInput.h"
#include <onnxruntime_cxx_api.h>
#ifdef _WIN32
#include <dml_provider_factory.h>
#include <windows.h>
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <chrono>
#include <thread>
#include <atomic>
namespace fs=std::filesystem; using namespace ba_stems;
using Progress=int(*)(void*,const char*);struct Cancelled:std::runtime_error{Cancelled():std::runtime_error("Cancelled") {}};
struct ProgressSink{fs::path path;Progress cb;void* user;void operator()(const std::string& s)const{if(cb&&!cb(user,s.c_str()))throw Cancelled();std::ofstream f(path,std::ios::trunc);f<<s;}};
void put32(std::ostream& f,uint32_t v){for(int i=0;i<4;i++)f.put(char(v>>(8*i)));}void put16(std::ostream& f,uint16_t v){f.put(char(v));f.put(char(v>>8));}
void header(std::ostream& f,uint32_t frames){auto bytes=frames*8;f.write("RIFF",4);put32(f,48+bytes);f.write("WAVEfmt ",8);put32(f,16);put16(f,3);put16(f,2);put32(f,44100);put32(f,352800);put16(f,8);put16(f,32);f.write("fact",4);put32(f,4);put32(f,frames);f.write("data",4);put32(f,bytes);}
struct Engine {
 Ort::Env env{ORT_LOGGING_LEVEL_WARNING,"BA-Stems"};fs::path model;std::unique_ptr<Ort::Session> session;FFT fft;std::vector<float> mix=std::vector<float>(2*L),mag=std::vector<float>(4*F*T),time=std::vector<float>(L);
 explicit Engine(fs::path p):model(std::move(p)){}
 void init(bool gpu,bool low){session.reset();Ort::SessionOptions opts;opts.SetIntraOpNumThreads(low?1:gpu?2:std::clamp((int)std::thread::hardware_concurrency()-1,2,6));if(low){opts.DisableCpuMemArena();opts.DisableMemPattern();}opts.SetInterOpNumThreads(1);opts.SetExecutionMode(ORT_SEQUENTIAL);opts.SetGraphOptimizationLevel(ORT_ENABLE_EXTENDED);opts.AddConfigEntry("session.intra_op.allow_spinning","0");opts.AddConfigEntry("session.inter_op.allow_spinning","0");
#ifdef _WIN32
 if(gpu){opts.DisableMemPattern();Ort::ThrowOnError(OrtSessionOptionsAppendExecutionProvider_DML(opts,0));}
#else
 (void)gpu;
#endif
session=std::make_unique<Ort::Session>(env,model.c_str(),opts);if(session->GetInputCount()!=2||session->GetOutputCount()!=2)throw std::runtime_error("Unexpected model I/O");}
 std::vector<float> run(){for(int c=0;c<2;c++)fft.spec(mix.data()+c*L,mag.data()+c*2*F*T);auto mem=Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,OrtMemTypeDefault);std::array<int64_t,3>a{1,2,L};std::array<int64_t,4>b{1,4,F,T};std::array<Ort::Value,2> in{Ort::Value::CreateTensor<float>(mem,mix.data(),mix.size(),a.data(),a.size()),Ort::Value::CreateTensor<float>(mem,mag.data(),mag.size(),b.data(),b.size())};const char* inputs[]={"mix","mag"};const char* outputs[]={"xt","xs"};auto result=session->Run(Ort::RunOptions{nullptr},inputs,in.data(),2,outputs,2);if(result[0].GetTensorTypeAndShapeInfo().GetShape()!=std::vector<int64_t>{1,4,2,L}||result[1].GetTensorTypeAndShapeInfo().GetShape()!=std::vector<int64_t>{1,4,4,F,T})throw std::runtime_error("Unexpected model output shape");auto wav=result[0].GetTensorData<float>();auto spec=result[1].GetTensorData<float>();std::vector<float> out(8*L);for(int k=0;k<8;k++){fft.inverse(spec+k*2*F*T,time.data());for(int j=0;j<L;j++){float v=wav[k*L+j]+time[j];if(!std::isfinite(v)||std::abs(v)>1000)throw std::runtime_error("Invalid model output");out[k*L+j]=v;}}return out;}
};
static int separate(const fs::path& input,const fs::path& dest,const fs::path& progress,const fs::path& log,const fs::path& model,bool gpu,Progress cb,void* user,bool low=false){std::ofstream lf(log,std::ios::app);ProgressSink notify{progress,cb,user};try{auto started=std::chrono::steady_clock::now();notify("reading WAV");WavInput inputWav(input);int len=inputWav.frames();std::vector<float> x;double mean=0,m2=0;for(int first=0;first<len;first+=32768){int n=std::min(32768,len-first);inputWav.read(first,n,x);for(int i=0;i<n;i++){double v=(x[2*i]+x[2*i+1])*.5;mean+=v;m2+=v*v;}}mean/=len;double sd=std::sqrt(std::max(0.,(m2-len*mean*mean)/(len-1)));if(sd<1e-8)throw std::runtime_error("Silent input");Engine eng(model);notify(low?"loading low-memory CPU model":gpu?"loading DirectML model":"loading CPU model");eng.init(gpu,low);constexpr int overlap=L/4,step=L-overlap;int count=1+(std::max(0,len-L)+step-1)/step;std::vector<float> pending(8*overlap),weight(overlap);std::array<std::ofstream,4> files;const char* names[]={"drums.wav","bass.wav","other.wav","vocals.wav"};fs::create_directories(dest);for(int s=0;s<4;s++){files[s].open(dest/names[s],std::ios::binary|std::ios::trunc);header(files[s],len);}int written=0;for(int j=0;j<count;j++){int start=j*step,n=std::min(L,len-start);inputWav.read(start,n,x);std::fill(eng.mix.begin(),eng.mix.end(),0.f);for(int i=0;i<n;i++)for(int c=0;c<2;c++)eng.mix[c*L+i]=float((x[2*i+c]-mean)/sd);notify(std::string(low?"LOW MEMORY ":gpu?"GPU ":"CPU ")+std::to_string(100*j/count)+"% - segment "+std::to_string(j+1)+"/"+std::to_string(count));auto out=eng.run();int emit=j+1<count?step:n;std::array<std::vector<float>,4> blocks;for(auto& b:blocks)b.resize(2*emit);for(int i=0;i<n;i++){float w=fade(i,n,overlap,j>0,j+1<count);for(int k=0;k<8;k++){float v=out[k*L+i]*w;if(j>0&&i<overlap)v+=pending[k*overlap+i];out[k*L+i]=v;}if(i<emit){float den=w+(j>0&&i<overlap?weight[i]:0.f);for(int s=0;s<4;s++){for(int c=0;c<2;c++)blocks[s][2*i+c]=float(out[(2*s+c)*L+i]/den*sd+mean*.25);}written++;}}for(int k=0;k<4;k++){files[k].write(reinterpret_cast<const char*>(blocks[k].data()),(std::streamsize)blocks[k].size()*sizeof(float));if(!files[k])throw std::runtime_error("WAV write failed");}if(j+1<count){for(int i=0;i<overlap;i++){weight[i]=fade(step+i,n,overlap,j>0,true);for(int k=0;k<8;k++)pending[k*overlap+i]=out[k*L+step+i];}}notify(std::string(low?"LOW MEMORY ":gpu?"GPU ":"CPU ")+std::to_string(100*(j+1)/count)+"% ("+std::to_string(j+1)+"/"+std::to_string(count)+")");}if(written!=len)throw std::runtime_error("Output length mismatch");for(auto&f:files){f.close();if(!f)throw std::runtime_error("WAV write failed");}lf<<"SUCCESS: four stems, "<<len<<" frames in "<<std::chrono::duration<double>(std::chrono::steady_clock::now()-started).count()<<" s\n";notify("4 stems ready");return 0;}catch(const Cancelled&){lf<<"Cancelled\n";return 2;}catch(const std::exception&e){lf<<e.what()<<std::endl;try{notify("failed - open latest stem log");}catch(...){}return 1;}}
#ifdef PALM_DLL
extern "C" __declspec(dllexport) int palmSeparate(const wchar_t* input,const wchar_t* dest,const wchar_t* progress,const wchar_t* log,const wchar_t* model,int gpu,Progress cb,void* user) noexcept {try{return separate(input,dest,progress,log,model,gpu!=0,cb,user);}catch(...){return 1;}}
#elif defined(_WIN32)
int wmain(int argc,wchar_t**argv){if(argc!=7)return 2;SetPriorityClass(GetCurrentProcess(),BELOW_NORMAL_PRIORITY_CLASS);return separate(argv[1],argv[2],argv[3],argv[4],argv[5],std::wstring(argv[6])==L"gpu",nullptr,nullptr,std::wstring(argv[6])==L"low");}
#else
int main(int argc,char**argv){if(argc!=7)return 2;return separate(argv[1],argv[2],argv[3],argv[4],argv[5],false,nullptr,nullptr,std::string(argv[6])=="low");}
#endif
