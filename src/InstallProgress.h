#pragma once
#include <algorithm>
#include <cstdint>
namespace palm_setup {
inline int part(int begin,int end,std::int64_t done,std::int64_t total) {
 if(total<=0)return begin;
 double fraction=std::clamp(double(done)/double(total),0.0,1.0);
 return std::min(99,begin+int((end-begin)*fraction));
}
inline int advance(int previous,int next){return std::max(previous,std::clamp(next,0,99));}
}
