#pragma once
#include <filesystem>
#include <fstream>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <stdexcept>
namespace ba_stems {
// Bounded stereo float32 WAV reader. The source stays on disk, even for long tracks.
class WavInput {
 std::ifstream file;std::streamoff offset=0;int count=0;
 static uint32_t read32(std::istream& f){unsigned char b[4];if(!f.read(reinterpret_cast<char*>(b),4))throw std::runtime_error("Truncated WAV");return uint32_t(b[0])|(uint32_t(b[1])<<8)|(uint32_t(b[2])<<16)|(uint32_t(b[3])<<24);}
 static uint16_t u16(const std::vector<unsigned char>& b,int i){return uint16_t(b[i]|(b[i+1]<<8));}
 static uint32_t u32(const std::vector<unsigned char>& b,int i){return uint32_t(b[i])|(uint32_t(b[i+1])<<8)|(uint32_t(b[i+2])<<16)|(uint32_t(b[i+3])<<24);}
public:
 explicit WavInput(const std::filesystem::path& p):file(p,std::ios::binary){char id[4];if(!file.read(id,4)||std::memcmp(id,"RIFF",4))throw std::runtime_error("Not RIFF WAV");read32(file);if(!file.read(id,4)||std::memcmp(id,"WAVE",4))throw std::runtime_error("Not WAVE");bool fmt=false;while(file.read(id,4)){auto n=read32(file);if(!std::memcmp(id,"fmt ",4)){if(n<16||n>4096)throw std::runtime_error("Bad WAV fmt");std::vector<unsigned char>b(n);if(!file.read(reinterpret_cast<char*>(b.data()),n))throw std::runtime_error("Bad WAV fmt");int tag=u16(b,0);if(tag==65534&&n>=40)tag=u16(b,24);fmt=tag==3&&u16(b,2)==2&&u32(b,4)==44100&&u16(b,14)==32;}else if(!std::memcmp(id,"data",4)){if(!fmt||n%8||n<16||n>44100u*8*301)throw std::runtime_error("Expected stereo float32 WAV at 44100 Hz (max 300s)");offset=static_cast<std::streamoff>(file.tellg());file.seekg(0,std::ios::end);if(static_cast<std::streamoff>(file.tellg())<offset+n)throw std::runtime_error("Incomplete WAV");count=int(n/8);return;}else file.seekg(n,std::ios::cur);if(n%2)file.seekg(1,std::ios::cur);}throw std::runtime_error("No WAV data");}
 int frames() const{return count;}
 void read(int first,int n,std::vector<float>& dest){if(first<0||n<0||first>count||n>count-first)throw std::runtime_error("WAV read outside bounds");dest.resize(2*n);file.clear();file.seekg(offset+std::streamoff(first)*8);if(!file.read(reinterpret_cast<char*>(dest.data()),std::streamsize(n)*8))throw std::runtime_error("Incomplete WAV");for(auto v:dest)if(!std::isfinite(v))throw std::runtime_error("Nonfinite input");}
};
}
