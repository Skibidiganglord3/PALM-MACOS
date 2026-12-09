#include "../src/InstallProgress.h"
#include <cassert>
#include <iostream>
int main(){using namespace palm_setup;int count=0;for(int a=0;a<100;a++)for(int b=a;b<=100;b++){int previous=a;for(int i=0;i<=100;i++){int n=part(a,b,i,100);assert(n>=previous&&n<=99);previous=n;++count;}}assert(part(35,80,0,90554649)==35);assert(part(35,80,90554649,90554649)==80);assert(part(35,80,-1,90554649)==35);assert(part(35,80,999999999,90554649)==80);assert(part(35,80,0,0)==35);assert(advance(80,35)==80);assert(advance(98,100)==99);std::cout<<"PASS: "<<count<<" progress samples, resume, monotonicity, bounds, no premature 100%\n";}
