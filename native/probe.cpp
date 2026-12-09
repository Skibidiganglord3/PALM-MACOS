#include <windows.h>
#include <iostream>
#include <filesystem>
#include "WavInput.h"
using Callback=int(*)(void*,const char*);
using Separate=int(*)(const wchar_t*,const wchar_t*,const wchar_t*,const wchar_t*,const wchar_t*,int,Callback,void*);
static int notify(void*,const char* s){std::cout<<s<<std::endl;return 1;}
int wmain(int argc,wchar_t** argv){if(argc!=2&&argc!=7)return 2;auto path=std::filesystem::absolute(argv[1]);auto lib=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);if(!lib){std::cerr<<"LoadLibrary failed: "<<GetLastError()<<"\n";return 3;}auto run=reinterpret_cast<Separate>(GetProcAddress(lib,"palmSeparate"));int result=run?0:4;if(run&&argc==7)result=run(argv[2],argv[3],argv[4],argv[5],argv[6],0,notify,nullptr);FreeLibrary(lib);if(!result&&argc==7){try{for(auto name:{"vocals.wav","other.wav","bass.wav","drums.wav"}){ba_stems::WavInput wav(std::filesystem::path(argv[3])/name);if(wav.frames()!=44100)return 5;std::vector<float> v;wav.read(0,wav.frames(),v);}}catch(...){return 6;}}if(!result)std::cout<<"PASS: native DLL loaded and unloaded"<<std::endl;return result;}
