#include "Core.h"
#include <fstream>
#include <iostream>
#include <iomanip>
#include <vector>
#include <cstdlib>
int main(int argc,char**argv){if(argc<2||argc>4){std::cerr<<"Usage: ba_analyse input.f32 [count] [beat_step]\nRaw little-endian mono float32 at 12000 Hz\n";return 2;}std::ifstream f(argv[1],std::ios::binary|std::ios::ate);if(!f){std::cerr<<"Cannot read file\n";return 2;}auto bytes=f.tellg();if(bytes<=0||bytes>12000*600*4||bytes%4){std::cerr<<"Invalid file (max 10 minutes)\n";return 2;}std::vector<float> x((size_t)bytes/4);f.seekg(0);if(!f.read(reinterpret_cast<char*>(x.data()),bytes))return 2;auto a=ba::analyse(x,12000,true,true,true,true,true,true);ba::Session s;s.reset(a);int count=argc>2?std::atoi(argv[2]):32;double step=argc>3?std::atof(argv[3]):.5;auto r=s.generate(ba::Mode::Find,count,step);std::cerr<<std::fixed<<std::setprecision(3)<<"BPM="<<a.bpm<<" confidence="<<a.confidence<<" duration="<<a.duration<<"s; "<<r.message<<"\n";for(double b:a.tempoAlternatives)std::cerr<<"alternative="<<b<<"\n";std::cout<<"pad,start_seconds,end_seconds\n";int i=0;for(auto c:s.state().chops)std::cout<<++i<<','<<std::fixed<<std::setprecision(6)<<c.start<<','<<c.end<<'\n';return 0;}
