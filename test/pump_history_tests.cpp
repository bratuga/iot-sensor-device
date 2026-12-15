#include "PumpHistory.h"
#include <cassert>
#include <iostream>
int main(){
 using namespace pumphistory;Data d;uint32_t t=history::MinTime;
 assert(!observe(d,0,On));assert(observe(d,t,Off));assert(observe(d,t+10,On));
 assert(!observe(d,t+20,On));assert(d.count==2&&d.observedUntil==t+20);
 assert(observe(d,t+30,Off));assert(d.events[1].time==t+10&&d.events[2].time==t+30);
 assert(!observe(d,t+15,On));assert(observe(d,t+31,Unknown));
 assert(observe(d,t+32,On));assert(valid(d));
 // Retain the pre-window state, but bound memory during rapid transitions.
 for(unsigned i=1;i<1000;++i)observe(d,t+32+i,i%2?On:Off);
 assert(d.count<=Capacity&&valid(d));
 observe(d,t+history::Retention+2000,Off);assert(d.count<=2&&valid(d));
 Data bad=d;bad.count=Capacity+1;assert(!valid(bad));
 bad=d;bad.events[0].state=9;assert(!valid(bad));
 Data reboot;observe(reboot,t,On);observe(reboot,t+100,On);
 observe(reboot,reboot.observedUntil+1,Unknown);observe(reboot,t+2000,Off);
 assert(reboot.events[1].time==t+101&&reboot.events[1].state==Unknown);
 std::cout<<"PASS pump history: ON/OFF durations, duplicates, unknown gap, rollback, capacity, retention and reboot boundary\n";
}
