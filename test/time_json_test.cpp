#include "OrbitTime.h"
#include <ArduinoJson.h>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <string>
uint32_t fakeMillis=0;bool fakeConnected=true;
WifiFake WiFi;
uint32_t millis(){return fakeMillis;}
void configTzTime(const char*,const char*,const char*){}
void sntp_set_time_sync_notification_cb(void(*)(timeval*)){}
int main(){
 setenv("TZ","WET0WEST,M3.5.0/1,M10.5.0",1);tzset();
 StaticJsonDocument<1024> doc;
 // 2026-12-04 21:09:26 UTC = WET.
 const time_t winter=1796418566;
 orbitTime::status(doc,winter);
 assert(doc["valid"]==true);
 assert(std::string(doc["localTime"].as<const char*>())=="2026-12-04 21:09:26 WET");
 assert(!doc["localTime"].as<JsonString>().isLinked());
 std::string serialized;serializeJson(doc,serialized);
 assert(serialized.find(R"(\u0000)")==std::string::npos);
 StaticJsonDocument<1024> roundtrip;
 assert(!deserializeJson(roundtrip,serialized));
 assert(std::string(roundtrip["localTime"].as<const char*>())=="2026-12-04 21:09:26 WET");
 orbitTime::status(doc,0);
 assert(doc["valid"]==false);
 assert(std::string(doc["localTime"].as<const char*>()).empty());
 orbitTime::status(doc,winter);
 assert(!doc["localTime"].as<JsonString>().isLinked());
 std::cout<<"PASS time JSON: owned date string, Lisbon WET, serialized response, invalid clock and repeated calls\n";
}
