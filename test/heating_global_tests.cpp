#include "HeatingGlobal.h"
#include <cassert>
#include <iostream>
int main(){
 heating::Runtime runtime;
 heating::RuntimeLayout layout;
 layout.zone[0]=0;
 runtime.configure(layout);
 bool requested=false,resume=false,saved=false,cancelled=false,storage=true;
 unsigned writes=0;uint32_t commandAt=100;
 auto persist=[&](bool on){++writes;saved=on;return storage;};
 auto cancel=[&]{cancelled=true;};
 auto command=[&](bool on,bool inhibited=false,bool thermal=false){
  return heating::requestControl(runtime,requested,resume,on,inhibited,thermal,commandAt,persist,cancel);
 };
 using R=heating::RequestResult;
 assert(command(true)==R::Inhibited);assert(!requested&&writes==0); // No invented feedback.
 runtime.connected=true;
 for(unsigned i:{0u,8u}){runtime.output[i].sent=runtime.output[i].acknowledged=true;runtime.report(i,false,1);}
 assert(command(true,true)==R::Inhibited);
 storage=false;assert(command(true)==R::StorageFailure);assert(!requested&&!runtime.armed);
 storage=true;assert(command(true)==R::Accepted);assert(saved&&requested&&runtime.armed);
 unsigned before=writes;
 assert(command(true)==R::Accepted&&writes==before); // Duplicate ON does not reset timing.
 runtime.stop(100);
 assert(command(true,false,true)==R::Accepted&&writes==before&&requested); // Thermal pause keeps intention.
 assert(command(false)==R::Accepted);
 assert(!requested&&!resume&&!runtime.armed&&!saved&&cancelled);
 runtime.report(8,false,101);runtime.report(0,false,101);
 storage=false;requested=true;resume=true;
 assert(command(false)==R::StorageFailure);assert(!runtime.armed&&!requested&&!resume);
 storage=true;assert(command(false)==R::Accepted&&!saved); // Retry OFF really persists.
 resume=true;requested=true;before=writes;
 assert(command(true)==R::Accepted&&resume&&writes==before); // Boot OFF checks still run.

 // Simulate a running pump: OFF keeps the open valve until pump OFF feedback.
 runtime=heating::Runtime();runtime.configure(layout);requested=resume=false;
 runtime.connected=true;
 auto confirm=[&](unsigned i,uint32_t now){auto&a=runtime.output[i];a.sent=a.acknowledged=true;runtime.report(i,a.command,now);};
 confirm(8,0);confirm(0,0);
 assert(command(true)==R::Accepted);runtime.demand[0]=true;runtime.tick(100,true);confirm(0,100);
 runtime.tick(120101,true);assert(runtime.output[8].command);confirm(8,120101);
 const auto serviceAt=runtime.serviceAt;
 assert(command(true)==R::Accepted&&runtime.serviceAt==serviceAt);
 commandAt=120102;assert(command(false)==R::Accepted);runtime.tick(120102,true);
 assert(!runtime.output[8].command&&runtime.output[0].command);
 confirm(8,120103);runtime.tick(120104,true);
 assert(!runtime.output[0].command);
 std::cout<<"Global heating: safe arm, storage failure/retry, duplicate ON, thermal pause, boot restore and OFF passed\n";
}
