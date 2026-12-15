#pragma once
#include "History.h"
namespace pumphistory {
constexpr unsigned Capacity=384;
enum State : uint32_t { Unknown=0, Off=1, On=2 };
struct Event { uint32_t time=0,state=Unknown; };
struct Data { uint32_t count=0,observedUntil=0; Event events[Capacity]{}; };
inline bool valid(const Data& d){
 if(d.count>Capacity)return false;
 for(unsigned i=0;i<d.count;++i)
  if(d.events[i].time<history::MinTime||d.events[i].state>On||
     (i&&d.events[i].time<=d.events[i-1].time))return false;
 return !d.count||d.observedUntil>=d.events[d.count-1].time;
}
inline bool observe(Data& d,uint32_t time,State state){
 if(time<history::MinTime||(d.count&&time<d.observedUntil))return false;
 d.observedUntil=time;
 // Keep the state immediately before the 48-hour boundary.
 while(d.count>1&&time-d.events[1].time>=history::Retention){
  for(unsigned i=1;i<d.count;++i)d.events[i-1]=d.events[i];
  --d.count;
 }
 if(d.count&&d.events[d.count-1].state==state)return false;
 if(d.count&&d.events[d.count-1].time==time){d.events[d.count-1].state=state;return true;}
 if(d.count==Capacity){for(unsigned i=1;i<d.count;++i)d.events[i-1]=d.events[i];--d.count;}
 d.events[d.count++]={time,state};return true;
}
}
