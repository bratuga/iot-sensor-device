#include "OtaUpload.h"
#include "OrbitTime.h"
#include "OrbitResources.h"
#include "PowerState.h"
#include "OrbitLog.h"
#include <DNSServer.h>
#include "Config.h"
#include "SettingsCommit.h"
#include "ConfigJournal.h"
#include "History.h"
#include "PumpHistory.h"
#include "ReadingTrend.h"
#include <SPIFFS.h>
#include <time.h>
#include <sys/time.h>
#include "HeatingCore.h"
#include "HeatingGlobal.h"
#include "HeatingRuntime.h"
#include "HeatingSnapshot.h"
#include "HeatingReadPlan.h"
#include "Bme280Direct.h"
#include "PumpThermalGuard.h"
#include "ThermostatCore.h"
#include "WebUi.h"
// Optional private build settings. include/secrets.h is excluded by .gitignore.
// Remove it and rebuild to stop applying test overrides.
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifdef LOCAL_AP_PASSWORD
static_assert(sizeof(LOCAL_AP_PASSWORD) == 1 ||
              (sizeof(LOCAL_AP_PASSWORD) >= 9 && sizeof(LOCAL_AP_PASSWORD) <= 64),
              "AP password must be empty or contain 8-63 characters");
#endif
#include <Adafruit_SSD1306.h>
#include <Arduino.h>
#include <DallasTemperature.h>
#include <ESPmDNS.h>
#include <OneWire.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Wire.h>
#include <knx/TunnelClient.h>
#include <cmath>
#include <cstring>
#include <memory>

namespace {
constexpr char FirmwareVersion[] = IOT_FIRMWARE_VERSION;
bool historyTimeSynced(time_t value) {
  return value >= history::MinTime && static_cast<uint64_t>(value) <= 4102444800ULL;
}
constexpr uint16_t LocalPort = 41000;
constexpr uint32_t SessionCooldown = 130000;
WebServer web(80);
WiFiUDP udp;
Bme280Direct bme;
TwoWire oledWire(1);
TwoWire *displayBus = &Wire;
String bmeI2cScan, oledI2cScan;
std::unique_ptr<OneWire> wire;
std::unique_ptr<DallasTemperature> ds;
std::unique_ptr<Adafruit_SSD1306> oled;
bool bmeOk = false, oledOk = false, converting = false, apActive = false, udpActive = false,
     mdns = false;
bool linkWasUp = false, needCooldown = false, updating = false, updateOk = false,
     uploadAllowed = false;
uint32_t lastUploadAt = 0, lostAt = 0, lastWifiAttempt = 0, lastSample = 0, conversionAt = 0,
         lastDisplay = 0, bootAt = 0, restartAt = 0;
bool restarting = false, firstSample = true;
enum class ConfigSavePhase : uint8_t { Idle, Stopping, Saved, Failed };
ConfigSavePhase configSavePhase = ConfigSavePhase::Idle;
bool pendingHeatingSave = false, pendingHeatingRestart = false;
String pendingHeatingBody;
std::unique_ptr<Config> pendingGeneralConfig;
String otaRejectReason;
int otaRejectStatus=400;
String configSaveMessage;
uint32_t configSaveStartedAt = 0, configRestartAt = 0;
constexpr uint32_t ConfigShutdownTimeoutMs = 90000;
IPAddress boundIp;
bool serialOverflow = false;
String csrf, lastEvent = "Arranque", apName, serialLine;
String adminSession;
uint32_t adminLastAt=0, adminBlockedUntil=0;
unsigned adminFailures=0;
String detectedRom[8];
heating::RuntimeLayout heatingLayout;
constexpr unsigned MaxRooms=16;
unsigned roomCount=0;
String heatingZones[MaxRooms];
heating::Runtime heat;
sensor::ReadingTrend ambientTrend[2];
bool heatingRequested=false, heatingResumePending=false;
device::PowerState powerState;
bool powerStorageOk=true;
bool powerThermoOffSent=false,powerThermoOffSeen=false,powerThermoOffAck=false;
uint32_t powerStoppedAt=0;
bool savePowerState(const device::PowerState& next){
 Preferences prefs;
 powerStorageOk=prefs.begin("orbit-power",false);
 if(powerStorageOk){powerStorageOk=prefs.putBytes("state",&next,sizeof(next))==sizeof(next);prefs.end();}
 return powerStorageOk;
}
void loadPowerState(){
 Preferences prefs;
 if(!prefs.begin("orbit-power",false)){powerState.paused=1;powerStorageOk=false;return;}
 if(prefs.isKey("state")&&(prefs.getBytesLength("state")!=sizeof(powerState)||
    prefs.getBytes("state",&powerState,sizeof(powerState))!=sizeof(powerState)||!powerState.valid())){
  powerState=device::PowerState();powerState.paused=1;powerStorageOk=false;
 }
 prefs.end();powerStoppedAt=millis();
}
bool persistHeatingRequest(bool requested) {
  Preferences prefs;
  if(!prefs.begin("heating",false)) return false;
  const bool saved=prefs.putBool("requested",requested)==1;
  prefs.end();
  return saved;
}
void loadHeatingRequest() {
  Preferences prefs;
  if(!prefs.begin("heating",true)) return;
  heatingRequested=prefs.getBool("requested",false);
  prefs.end();
  heatingResumePending=heatingRequested;
}
heating::PumpThermalSupervisor pumpThermalGuard;
struct HeatConfig {
 bool enabled=false;
 uint16_t globalCommand=0, globalStatus=0;
 uint16_t command[9]={}, feedback[9]={}, enable[MaxRooms]={}, status[MaxRooms]={}, temperature[MaxRooms]={}, setpoint[MaxRooms]={};
 bool external[MaxRooms]={}, bmeFallback[MaxRooms]={};
 float margin[MaxRooms]={};
 uint32_t openMs=120000, maxAgeMs=300000, serviceMs=900000, pauseMs=300000;
} hc;
bool globalStatusDirty=true, globalReadCommand=false, globalReadStatus=false;
bool requestHeatingControl(bool on, bool allRooms, String& why);
heating::ZoneInput hz[MaxRooms];
heating::ZoneInput effective[MaxRooms];
bool roomStatusDirty[MaxRooms]={}, roomReadCommand[MaxRooms]={}, roomReadStatus[MaxRooms]={};
bool setpointReceived[MaxRooms]={};
uint32_t setpointSerial=0, setpointPending[MaxRooms]={};
bool setpointFailed[MaxRooms]={};
heating::Snapshot heatCache[MaxRooms];
bool heatCacheDirty=false, heatCacheUrgent=false, heatCacheSaveOk=true;
uint32_t heatCacheSavedAt=0;
void loadHeatingValues();
void saveHeatingValues(bool force=false);
bool zoneEnabled[MaxRooms]={}, zoneDemand[MaxRooms]={};
int zoneMode[MaxRooms]={}; // 0 automatic, 1 manual off, 2 manual on
uint32_t heatPoll=0, heatSend=0;
heating::ReadSweep heatReadSweep;
bool heatFeedbackRead[9]={};
uint32_t heatToken=1000, heatPending[9]={};
bool heatingSafe();
void heatingTelegram(const knxip::Telegram &t);
void heatingLoop(uint32_t now);
void configSaveLoop(uint32_t now);
void scheduleConfigRestart();
unsigned romCount = 0;
constexpr unsigned MaxLogs=48;
String logs[MaxLogs];
unsigned logCount = 0, logNext = 0;
struct Reading {
  float value = NAN;
  bool valid = false;
  uint32_t at = 0;
  sensor::Publication publication;
};
Reading readings[5];
bool fresh(unsigned i, uint32_t now);
history::Data historyData;
uint32_t historySeq=0, historyRetry=0; int historySlot=-1;
bool historyStorage=false;
const char *const historyPaths[]={"/history0.bin","/history1.bin"};
bool readHistoryFile(unsigned slot, history::Data &out, uint32_t &seq) {
  File f=SPIFFS.open(historyPaths[slot],"r"); if(!f)return false;
  configjournal::Header h{};
  if(f.size()!=sizeof(h)+sizeof(out)||f.read(reinterpret_cast<uint8_t*>(&h),sizeof(h))!=sizeof(h)||
     h.magic!=configjournal::Magic||h.length!=sizeof(out)||
     f.read(reinterpret_cast<uint8_t*>(&out),sizeof(out))!=sizeof(out)||out.count>history::Capacity||
     !configjournal::valid(h,sizeof(h)+sizeof(out),reinterpret_cast<const char*>(&out)))return false;
  for(unsigned i=0;i<out.count;++i)if(out.records[i].time<history::MinTime ||
     (i&&out.records[i].time<=out.records[i-1].time))return false;
  seq=h.sequence;return true;
}
void loadHistory(){
  historyStorage=SPIFFS.begin(false); if(!historyStorage){orbitSerial().println("Historico: armazenamento indisponivel");return;}
  history::Data a{},b{};uint32_t x=0,y=0;bool av=readHistoryFile(0,a,x),bv=readHistoryFile(1,b,y);
  if(av||bv){unsigned slot=configjournal::newest(av,x,bv,y);historyData=slot?b:a;historySeq=slot?y:x;historySlot=int(slot);}
}
bool saveHistory(const history::Data &data){
  if(!historyStorage)return false;
  unsigned slot=historySlot==0?1:0;uint32_t seq=historySeq+1;
  configjournal::Header h{configjournal::Magic,seq,sizeof(data),configjournal::crc32(reinterpret_cast<const char*>(&data),sizeof(data))};
  File f=SPIFFS.open(historyPaths[slot],"w");if(!f)return false;
  bool ok=f.write(reinterpret_cast<const uint8_t*>(&h),sizeof(h))==sizeof(h)&&f.write(reinterpret_cast<const uint8_t*>(&data),sizeof(data))==sizeof(data);
  f.flush();f.close();history::Data verified{};uint32_t actual=0;
  if(!ok||!readHistoryFile(slot,verified,actual)||actual!=seq||memcmp(&verified,&data,sizeof(data)))return false;
  historySlot=int(slot);historySeq=seq;return true;
}
pumphistory::Data pumpHistory;
uint32_t pumpHistorySeq=0,pumpHistoryWriteAt=0;
int pumpHistorySlot=-1;
bool pumpHistoryDirty=false,pumpHistorySession=false;
bool readPumpHistory(unsigned slot,pumphistory::Data& out,uint32_t& seq){
 File f=SPIFFS.open(slot?"/pump1.bin":"/pump0.bin","r");if(!f)return false;
 configjournal::Header h{};
 if(f.size()!=sizeof(h)+sizeof(out)||f.read(reinterpret_cast<uint8_t*>(&h),sizeof(h))!=sizeof(h)||
    h.length!=sizeof(out)||f.read(reinterpret_cast<uint8_t*>(&out),sizeof(out))!=sizeof(out)||
    !configjournal::valid(h,sizeof(h)+sizeof(out),reinterpret_cast<const char*>(&out))||!pumphistory::valid(out))return false;
 seq=h.sequence;return true;
}
void loadPumpHistory(){
 if(!historyStorage)return;
 std::unique_ptr<pumphistory::Data>a(new pumphistory::Data),b(new pumphistory::Data);
 uint32_t x=0,y=0;bool av=readPumpHistory(0,*a,x),bv=readPumpHistory(1,*b,y);
 if(av||bv){
  unsigned slot=configjournal::newest(av,x,bv,y);pumpHistory=slot?*b:*a;pumpHistorySeq=slot?y:x;pumpHistorySlot=int(slot);
  // Close the previous session at its last persisted observation, not at reboot time.
  if(pumpHistory.count)pumphistory::observe(pumpHistory,pumpHistory.observedUntil+1,pumphistory::Unknown);
 }
}
void observePumpHistory(pumphistory::State state){
 time_t now=time(nullptr);if(!historyTimeSynced(now)||!historyStorage)return;
 if(pumphistory::observe(pumpHistory,uint32_t(now),state))pumpHistoryDirty=true;
 pumpHistorySession=true;
}
void historyLoop(uint32_t now){
  if(!historyStorage||!sensor::elapsed(now,bootAt,2000)||!sensor::elapsed(now,historyRetry,60000))return;
  time_t t=time(nullptr);if(!historyTimeSynced(t))return;
  history::Record r{};r.time=uint32_t(t);const unsigned indexes[]={3,4,0};bool any=false;
  r.value[3]=history::Missing; // Reserved legacy humidity slot; no longer sampled.
  for(unsigned i=0;i<3;i++){bool ok=fresh(indexes[i],now);r.value[i]=history::encode(readings[indexes[i]].value,ok);any|=r.value[i]!=history::Missing;}
  r.value[4]=heat.output[heating::Runtime::Pump].known ? (heat.output[heating::Runtime::Pump].reported ? 1 : 0) : history::Missing;
  if(!any)return;
  history::Data next=historyData;if(!history::add(next,r))return;
  historyRetry=now;if(saveHistory(next))historyData=next;else orbitSerial().println("Historico: falha ao guardar");
}

device::RelayState relays[4];
struct LocalInputState { bool raw=false, active=false, dirty=false; uint32_t changedAt=0; } inputs[4];
bool thermoDemand=false, thermoSentDemand=false, thermoReported=false, thermoFeedbackKnown=false;
bool thermoDirty=true, thermoSetpointDirty=true, thermoPending=false, thermoFailed=false;
bool thermoSaveOffCommandSent=false, thermoSaveOffFeedbackSeen=false;
uint32_t thermoCommandAt=0, thermoSendAt=0, thermoSetpointAt=0;
constexpr uint32_t ThermoSetpointToken=0x700002u;
uint32_t thermoSequence=0,thermoPendingToken=0;
uint32_t nextThermoToken(){thermoSequence=(thermoSequence+1)&0x00ffffffu;return 0x74000000u|thermoSequence;}
void thermostatLoop(uint32_t now);
void inputLoop(uint32_t now);
void setRelay(unsigned i, bool on);
uint32_t ipNumber(IPAddress ip) {
  return (uint32_t(ip[0]) << 24) | (uint32_t(ip[1]) << 16) | (uint32_t(ip[2]) << 8) | ip[3];
}
IPAddress ipAddress(uint32_t n) {
  return IPAddress(uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n));
}
String groupText(uint16_t g) {
  return String(g >> 11) + "/" + String((g >> 8) & 7) + "/" + String(g & 255);
}
String individualText(uint16_t a) {
  return String(a >> 12) + "." + String((a >> 8) & 15) + "." + String(a & 255);
}
void logTelegram(const String &s) {
  logs[logNext] = s;
  logNext = (logNext + 1) % MaxLogs;
  if (logCount < MaxLogs)
    ++logCount;
  orbitSerial().println(s);
}
bool fresh(unsigned i, uint32_t now) {
  return readings[i].valid && !sensor::elapsed(now, readings[i].at, config.sampleMs * 3 + 1000);
}
class UdpTransport : public knxip::Transport {
  bool send(const knxip::Endpoint &p, const uint8_t *bytes, size_t size) override {
    if (!udpActive || WiFi.status() != WL_CONNECTED)
      return false;
    if (!udp.beginPacket(ipAddress(p.ip), p.port))
      return false;
    size_t n = udp.write(bytes, size);
    bool sent = udp.endPacket() == 1;
    return n == size && sent;
  }
} transport;
class Events : public knxip::Listener {
  void onTelegram(const knxip::Telegram &) override;
  void onEvent(knxip::Event e, uint16_t detail) override;
  void onSent(uint32_t token, bool ok) override {
    if (token && token == thermoPendingToken) {
      if(powerState.paused&&!thermoSentDemand)powerThermoOffAck=ok;
      thermoPending = ok && !(thermoFeedbackKnown && thermoReported==thermoSentDemand &&
        (!powerState.paused||powerThermoOffSeen));
      if (ok && !thermoPending) thermoDirty = thermoReported!=thermoDemand;
      thermoFailed = !ok;
      if (!ok) thermoDirty = true;
    }
    if (token == ThermoSetpointToken) thermoSetpointDirty = !ok;
    if (token >= 0x710000u && token < 0x710004u && !ok)
      inputs[token - 0x710000u].dirty = true;
    for(unsigned i=0;i<roomCount;++i)if(token&&token==setpointPending[i]){
      setpointPending[i]=0;setpointFailed[i]=!ok;
    }
    for(unsigned i=0;i<9;++i)if(token&&token==heatPending[i]){if(!heat.active(i)||!heat.output[i].sent)continue;heat.acknowledge(i,ok);heatFeedbackRead[i]=ok&&!heat.confirmed(i,heat.output[i].command,millis());if(!ok){heat.output[i].sent=false;heat.trip(millis(),heating::Runtime::Failure::Transport,int(i));}}
    if (token >= 1 && token <= 5)
      readings[token - 1].publication.complete(ok, millis());
    if (token >= 100 && token < 104) relays[token - 100].complete(ok);
  }
} events;
knxip::TunnelClient tunnel(transport, events);
void pumpHistoryLoop(uint32_t now){
 const bool known=!config.thermostatMode&&hc.enabled&&tunnel.state()==knxip::State::Connected&&heat.output[8].known;
 observePumpHistory(known?(heat.output[8].reported?pumphistory::On:pumphistory::Off):pumphistory::Unknown);
 if(!pumpHistorySession||!historyStorage||
    (!pumpHistoryDirty&&!sensor::elapsed(now,pumpHistoryWriteAt,history::Interval*1000UL))||
    !sensor::elapsed(now,pumpHistoryWriteAt,1000))return;
 pumpHistoryWriteAt=now;
 unsigned slot=pumpHistorySlot==0?1:0;uint32_t seq=pumpHistorySeq+1;
 configjournal::Header h{configjournal::Magic,seq,sizeof(pumpHistory),configjournal::crc32(reinterpret_cast<const char*>(&pumpHistory),sizeof(pumpHistory))};
 File f=SPIFFS.open(slot?"/pump1.bin":"/pump0.bin","w");if(!f)return;
 bool ok=f.write(reinterpret_cast<const uint8_t*>(&h),sizeof(h))==sizeof(h)&&
   f.write(reinterpret_cast<const uint8_t*>(&pumpHistory),sizeof(pumpHistory))==sizeof(pumpHistory);
 f.flush();f.close();
 std::unique_ptr<pumphistory::Data>verified(new pumphistory::Data);uint32_t actual=0;
 if(ok&&readPumpHistory(slot,*verified,actual)&&actual==seq&&!memcmp(verified.get(),&pumpHistory,sizeof(pumpHistory))){
  pumpHistorySlot=int(slot);pumpHistorySeq=seq;pumpHistoryDirty=false;
 }else orbitSerial().println("Historico da bomba: falha ao guardar");
}
const char *stateName() {
  switch (tunnel.state()) {
  case knxip::State::Stopped:
    return "parado";
  case knxip::State::Connecting:
    return "a ligar";
  case knxip::State::Connected:
    return "ligado";
  case knxip::State::Closing:
    return "a desligar";
  case knxip::State::Backoff:
    return "a aguardar reconexao";
  case knxip::State::Blocked:
    return "bloqueado";
  }
  return "desconhecido";
}
void Events::onEvent(knxip::Event e, uint16_t detail) {
  lastEvent = "Evento KNX " + String(int(e)) + " / " + String(detail);
  if (e == knxip::Event::Connected) {
    globalStatusDirty=true;
    thermoPendingToken=0;powerThermoOffSent=powerThermoOffSeen=powerThermoOffAck=false;
    thermoDirty = thermoSetpointDirty = true;
    thermoPending = thermoFeedbackKnown = false;
    if(configSavePhase==ConfigSavePhase::Stopping&&!pendingHeatingSave&&config.thermostatMode){
      thermoSaveOffCommandSent=false;
      thermoSaveOffFeedbackSeen=false;
    }
    for (auto &in : inputs) in.dirty = true;
    for(auto &pending:heatFeedbackRead)pending=false;
    heatReadSweep.start(roomCount);heatPoll=millis()-500;
    for (auto &r : relays) r.reconnect();
    lastEvent = "KNX ligado: " + individualText(tunnel.individualAddress());
    for (auto &r : readings)
      r.publication.reconnect();
  }
  orbitSerial().println(lastEvent);
}
void Events::onTelegram(const knxip::Telegram &t) {
  String s = String(millis() / 1000) + "s " + individualText(t.source) + " > " +
             groupText(t.group) + " " +
             (t.operation == knxip::Operation::Read    ? "READ"
              : t.operation == knxip::Operation::Write ? "WRITE"
                                                       : "RESPONSE");
  for (unsigned i = 0; i < t.size; ++i) {
    char h[4];
    snprintf(h, sizeof(h), " %02X", t.data[i]);
    s += h;
  }
  logTelegram(s);
  if (!config.thermostatMode) heatingTelegram(t);
  if (updating || restarting) return;
  if (config.thermostatMode) {
    uint16_t setpoint=0, demand=0, feedback=0;
    sensor::parseGroup(config.thermostatSetpointGroup.c_str(),setpoint);
    sensor::parseGroup(config.thermostatDemandGroup.c_str(),demand);
    sensor::parseGroup(config.thermostatFeedbackGroup.c_str(),feedback);
    bool value;
    if (t.group==feedback && t.operation!=knxip::Operation::Read && t.asBool(value)) {
      thermoReported=value;thermoFeedbackKnown=true;
      if(powerState.paused&&powerThermoOffSent&&!value)powerThermoOffSeen=true;
      if(powerState.paused&&value)powerThermoOffSeen=false;
      if(configSavePhase==ConfigSavePhase::Stopping&&!pendingHeatingSave&&
         thermoSaveOffCommandSent&&!value)thermoSaveOffFeedbackSeen=true;
      if(thermoPending && value==thermoSentDemand){thermoPending=false;thermoFailed=false;}
      if(!thermoPending){thermoDirty=value!=thermoDemand;thermoFailed=false;}
    }
    if (t.operation==knxip::Operation::Read && t.group==setpoint) {
      uint8_t bytes[2];
      if (sensor::encodeDpt9(config.thermostatSetpoint,bytes)) tunnel.respond(setpoint,bytes,2,false);
    }
    if (t.operation==knxip::Operation::Read && t.group==feedback && thermoFeedbackKnown) {
      uint8_t current=thermoReported?1:0;tunnel.respond(feedback,&current,1,true);
    }
    if (t.operation==knxip::Operation::Write && t.group==setpoint && t.size==2) {
      uint16_t raw=(uint16_t(t.data[0])<<8)|t.data[1];
      int16_t mantissa=int16_t(raw&0x7ff);if(mantissa&0x400)mantissa|=~int16_t(0x7ff);
      float target=0.01f*mantissa*(1u<<((raw>>11)&15));
      if(raw!=0x7fff&&target>=5&&target<=30&&std::isfinite(target)) {
        thermoSetpointDirty=false;
        if(std::fabs(config.thermostatSetpoint-target)>0.001f){
          config.thermostatSetpoint=target;
          if(!saveConfig(config)) orbitSerial().println("Termostato: falha ao guardar setpoint KNX");
        }
      }
    }
    if (t.operation==knxip::Operation::Read && t.group==demand) {
      uint8_t value=thermoDemand?1:0;tunnel.respond(demand,&value,1,true);
    }
  }
  for (unsigned i = 0; i < 4; ++i) {
    const auto &r = config.relay[i];
    if (!r.enabled) continue;
    uint16_t command, feedback;
    sensor::parseGroup(r.commandGroup.c_str(), command);
    sensor::parseGroup(r.feedbackGroup.c_str(), feedback);
    bool value;
    if (t.operation == knxip::Operation::Write && t.group == command && t.asBool(value))
      setRelay(i, value);
    if (t.operation == knxip::Operation::Read && t.group == feedback)
      relays[i].requestRead();
  }
  if (t.operation != knxip::Operation::Read) return;
  for (unsigned i = 0; i < 5; ++i) {
    uint16_t group;
    uint8_t bytes[2];
    if (config.channel[i].enabled && sensor::parseGroup(config.channel[i].group.c_str(), group) &&
        group == t.group && fresh(i, millis()) && sensor::encodeDpt9(readings[i].value, bytes))
      tunnel.respond(group, bytes, 2, false, 0);
  }
}
void setRelay(unsigned i, bool on) {
  if (i >= 4 || !config.relay[i].enabled || (on&&powerState.paused)) return;
  digitalWrite(config.relay[i].gpio, device::relayLevel(on, config.relay[i].activeLow) ? HIGH : LOW);
  relays[i].command(on);
}
void initRelays() {
  for (unsigned i = 0; i < 4; ++i) {
    if (!config.relay[i].enabled) continue;
    // Preload OFF before enabling output; hardware pull resistors are still required at reset.
    digitalWrite(config.relay[i].gpio, device::relayLevel(false, config.relay[i].activeLow) ? HIGH : LOW);
    pinMode(config.relay[i].gpio, OUTPUT);
  }
}
void initInputs() {
  for (unsigned i=0;i<4;++i) {
    const auto &c=config.input[i];if(!c.enabled)continue;
    // GPIO34/35/36/39 have no internal pulls; use an external resistor.
    pinMode(c.gpio,c.gpio>=34?INPUT:(c.activeLow?INPUT_PULLUP:INPUT_PULLDOWN));
    inputs[i].raw=inputs[i].active=(digitalRead(c.gpio)==(c.activeLow?LOW:HIGH));
    inputs[i].changedAt=millis();inputs[i].dirty=true;
  }
}
bool powerBlocksGroup(uint16_t group){
 if(!powerState.paused||!group)return false;
 uint16_t configured=0;
 if(config.thermostatMode&&sensor::parseGroup(config.thermostatDemandGroup.c_str(),configured)&&group==configured)return true;
 if(!config.thermostatMode&&hc.enabled)for(unsigned i=0;i<9;i++)if(heat.active(i)&&hc.command[i]==group)return true;
 for(const auto &relay:config.relay)if(relay.enabled&&sensor::parseGroup(relay.commandGroup.c_str(),configured)&&group==configured)return true;
 return false;
}
void inputLoop(uint32_t now) {
  for (unsigned i=0;i<4;++i) {
    const auto &c=config.input[i];if(!c.enabled)continue;
    auto &v=inputs[i];bool raw=digitalRead(c.gpio)==(c.activeLow?LOW:HIGH);
    if(raw!=v.raw){v.raw=raw;v.changedAt=now;}
    if(raw!=v.active&&sensor::elapsed(now,v.changedAt,50)){v.active=raw;v.dirty=true;}
    uint16_t group;
    if(v.dirty&&tunnel.state()==knxip::State::Connected&&
       sensor::parseGroup(c.group.c_str(),group)&&
       !powerBlocksGroup(group)&&
       tunnel.writeBool(group,v.active,0x710000u+i)==knxip::Result::Queued)v.dirty=false;
  }
}
void thermostatLoop(uint32_t now) {
  if(!config.thermostatMode)return;
  bool valid=config.bmeEnabled&&fresh(0,now);
  bool desired=thermostat::demand(!powerState.paused&&config.thermostatOn,valid,thermoDemand,
    readings[0].value,config.thermostatSetpoint,config.thermostatMargin);
  if(desired!=thermoDemand){thermoDemand=desired;thermoDirty=true;thermoFailed=false;}
  if(tunnel.state()!=knxip::State::Connected)return;
  if(thermoSetpointDirty&&sensor::elapsed(now,thermoSetpointAt,5000)){
    uint16_t group;uint8_t bytes[2];
    if(sensor::parseGroup(config.thermostatSetpointGroup.c_str(),group)&&
       sensor::encodeDpt9(config.thermostatSetpoint,bytes)&&
       tunnel.write(group,bytes,2,false,ThermoSetpointToken)==knxip::Result::Queued){
      thermoSetpointDirty=false;thermoSetpointAt=now;
    }
  }
  if(thermoPending&&sensor::elapsed(now,thermoCommandAt,30000)){
    thermoPending=false;thermoFailed=true;
  }
  if(!thermoDirty||thermoPending||(thermoFailed&&!powerState.paused)||!sensor::elapsed(now,thermoSendAt,1000))return;
  uint16_t group;
  const uint32_t commandToken=nextThermoToken();
  if(sensor::parseGroup(config.thermostatDemandGroup.c_str(),group)&&
     tunnel.writeBool(group,thermoDemand,commandToken)==knxip::Result::Queued){
    thermoPendingToken=commandToken;
    if(powerState.paused&&!thermoDemand){powerThermoOffSent=true;powerThermoOffSeen=powerThermoOffAck=false;}
    if(configSavePhase==ConfigSavePhase::Stopping&&!pendingHeatingSave&&!thermoDemand){
      thermoSaveOffCommandSent=true;
      thermoSaveOffFeedbackSeen=false;
    }
    thermoSentDemand=thermoDemand;thermoPending=true;thermoCommandAt=thermoSendAt=now;
  }
}
void publishRelays(uint32_t now) {
  if (tunnel.state() != knxip::State::Connected) return;
  for (unsigned i = 0; i < 4; ++i) {
    auto &r = relays[i];
    if (!config.relay[i].enabled || !r.due(now)) continue;
    uint16_t group;
    if (!sensor::parseGroup(config.relay[i].feedbackGroup.c_str(), group)) continue;
    const uint8_t value = r.on ? 1 : 0;
    const bool response = r.readRequested;
    auto result = response ? tunnel.respond(group, &value, 1, true, 100 + i)
                           : tunnel.writeBool(group, r.on, 100 + i);
    if (result == knxip::Result::Queued) r.queued(now, response);
  }
}
void setReading(unsigned i, float value, bool valid, uint32_t now) {
  auto &r = readings[i];
  value += config.channel[i].offset;
  r.valid = valid && std::isfinite(value);
  if (i == 1)
    r.valid = r.valid && value >= 0 && value <= 100;
  r.value = r.valid ? value : NAN;
  r.at = now;
}
String scanI2c(TwoWire &bus) {
  String found;
  for (uint8_t address = 0x08; address <= 0x77; ++address) {
    bus.beginTransmission(address);
    if (bus.endTransmission() == 0) {
      char hex[7];
      snprintf(hex, sizeof(hex), "0x%02X", address);
      if (found.length()) found += ", ";
      found += hex;
    }
  }
  return found.length() ? found : "nenhum";
}
String bmeChipId(TwoWire &bus, bool repeatedStart) {
  uint8_t address = config.bmeAddress;
  bus.beginTransmission(address);
  bus.write(uint8_t(0xD0));
  uint8_t error = bus.endTransmission(!repeatedStart);
  if (error != 0) return "escrita falhou: " + String(error);
  if (bus.requestFrom(address, uint8_t(1)) != 1) return "leitura falhou";
  char result[7];
  snprintf(result, sizeof(result), "0x%02X", bus.read());
  return String(result);
}
void initSensors() {
  bool sharedOled = config.oledEnabled && config.oledSda < 0;
  if (config.bmeEnabled || sharedOled) {
    Wire.setPins(config.sda, config.scl);
    Wire.begin();
    Wire.setClock(50000);
    Wire.setTimeOut(50);
    delay(50);
    bmeI2cScan = scanI2c(Wire);
    delay(10);
    orbitSerial().println("I2C principal: SDA=" + String(config.sda) + " SCL=" + String(config.scl) +
                   " encontrados=" + bmeI2cScan);
  }
  if (config.oledEnabled && !sharedOled) {
    oledWire.setPins(config.oledSda, config.oledScl);
    oledWire.begin();
    oledWire.setClock(100000);
    oledWire.setTimeOut(50);
    displayBus = &oledWire;
  }
  if (config.oledEnabled && config.oledReset >= 0) {
    // The built-in OLED can remain in reset across a software reboot. Release it
    // before the address scan so the scan reflects the actual display bus.
    digitalWrite(config.oledReset, HIGH);
    pinMode(config.oledReset, OUTPUT);
    delay(5);
    digitalWrite(config.oledReset, LOW);
    delay(10);
    digitalWrite(config.oledReset, HIGH);
    delay(50);
  }
  if (config.oledEnabled && !sharedOled) {
    oledI2cScan = scanI2c(oledWire);
    orbitSerial().println("I2C OLED: SDA=" + String(config.oledSda) + " SCL=" + String(config.oledScl) +
                   " encontrados=" + oledI2cScan);
  } else {
    oledI2cScan = bmeI2cScan;
  }
  if (config.bmeEnabled) {
    bmeOk = bme.begin(config.bmeAddress, Wire);
    if (!bmeOk)
      orbitSerial().println("BME falha: " + String(bme.lastError()) +
                     " reg=0x" + String(bme.lastRegister(), HEX) +
                     " | ID: " + bmeChipId(Wire, false) + " | scan: " + scanI2c(Wire));
    orbitSerial().println(bmeOk ? "BME280: pronto" : "BME280: inicializacao falhou");
  }
  if (config.oneWire >= 0) {
    wire.reset(new OneWire(config.oneWire));
    ds.reset(new DallasTemperature(wire.get()));
    ds->begin();
    ds->setResolution(12);
    ds->setWaitForConversion(false);
    DeviceAddress address;
    for (unsigned i = 0; i < ds->getDeviceCount() && romCount < 8; ++i) {
      if (!ds->getAddress(address, i) || address[0] != 0x28)
        continue;
      char s[17];
      for (unsigned j = 0; j < 8; ++j)
        snprintf(s + 2 * j, 3, "%02X", address[j]);
      detectedRom[romCount++] = s;
    }
  }
  if (config.oledEnabled) {
    oled.reset(new Adafruit_SSD1306(128, config.oledHeight, displayBus, config.oledReset));
    oledOk = oled->begin(SSD1306_SWITCHCAPVCC, config.oledAddress, true, false);
    displayBus->beginTransmission(config.oledAddress);
    oledOk = (displayBus->endTransmission() == 0) && oledOk;
    orbitSerial().println("OLED: SDA=" + String(config.oledSda < 0 ? config.sda : config.oledSda) +
                   " SCL=" + String(config.oledScl < 0 ? config.scl : config.oledScl) +
                   " RST=" + String(config.oledReset) +
                   " endereco=0x" + String(config.oledAddress, HEX) +
                   (oledOk ? " pronto" : " nao detetado/inicializacao falhou"));
    if (oledOk) {
      oled->clearDisplay();
      oled->setTextSize(1);
      oled->setTextColor(SSD1306_WHITE);
      oled->display();
    }
  }
}
void sampleSensors(uint32_t now) {
  if (converting && sensor::elapsed(now, conversionAt, 800)) {
    converting = false;
    for (unsigned j = 0; j < 2; ++j) {
      uint8_t rom[8];
      float v = NAN;
      bool ok = sensor::parseRom(config.rom[j].c_str(), rom);
      if (ok)
        v = ds->getTempC(rom);
      setReading(3 + j, v, ok && v >= -55 && v <= 125, now);
    }
  }
  if (!firstSample && !sensor::elapsed(now, lastSample, config.sampleMs))
    return;
  firstSample = false;
  lastSample = now;
  if (config.bmeEnabled) {
    if (!bmeOk)
      bmeOk = bme.begin(config.bmeAddress, Wire);
    if (bmeOk) {
      float t = NAN, h = NAN, p = NAN;
      bool measured = bme.sample(t, h, p);
      bool ok = measured && std::isfinite(t) && std::isfinite(h) && std::isfinite(p) &&
                t >= -40 && t <= 85 &&
                h >= 0 && h <= 100 && p >= 30000 && p <= 110000;
      setReading(0, t, ok, now);
      setReading(1, h, ok, now);
      setReading(2, p, ok, now);
      if (!ok) {
        orbitSerial().println("BME amostra falhou: " + String(bme.lastError()) +
                       " reg=0x" + String(bme.lastRegister(), HEX) +
                       " T=" + String(t) + " H=" + String(h) + " P=" + String(p));
        bmeOk = false;
      }
    }
  }
  if (ds && !converting) {
    ds->requestTemperatures();
    conversionAt = now;
    converting = true;
  }
}
void publish(uint32_t now) {
  if (tunnel.state() != knxip::State::Connected)
    return;
  for (unsigned i = 0; i < 5; ++i) {
    auto &c = config.channel[i];
    auto &r = readings[i];
    if (!c.enabled || !fresh(i, now) || !r.publication.due(r.value, now, c.policy))
      continue;
    uint16_t g;
    uint8_t bytes[2];
    if (sensor::parseGroup(c.group.c_str(), g) && sensor::encodeDpt9(r.value, bytes) &&
        tunnel.write(g, bytes, 2, false, i + 1) == knxip::Result::Queued)
      r.publication.queued(r.value, now);
  }
}
DNSServer recoveryDns;
const char *apPassword() { return "iot-device"; }
void openAp() {
  if (apActive)
    return;
  WiFi.mode(WIFI_AP_STA);
  apName = "iot-device";
  apActive = WiFi.softAP(apName.c_str(), apPassword());
  if(apActive)recoveryDns.start(53,"*",WiFi.softAPIP());
  orbitSerial().println("AP: " + apName + " | http://192.168.4.1 | utilizador admin");
}
void network(uint32_t now) {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (udpActive && (!connected || WiFi.localIP() != boundIp)) {
    tunnel.networkLost(now);
    tunnel.stop(now);
    udp.stop();
    udpActive = false;
    needCooldown = true;
    lostAt = now;
  }
  if (!connected) {
    if (linkWasUp) {
      orbitSerial().println("Wi-Fi perdido");
      if (mdns) {
        MDNS.end();
        mdns = false;
      }
    }
    linkWasUp = false;
    if (!config.ssid.isEmpty() && sensor::elapsed(now, lastWifiAttempt, 30000)) {
      lastWifiAttempt = now;
      WiFi.begin(config.ssid.c_str(), config.wifiPassword.c_str());
    }
    if (sensor::elapsed(now, bootAt, 60000) && !apActive)
      openAp();
    return;
  }
  if(apActive&&WiFi.softAPgetStationNum()==0){recoveryDns.stop();WiFi.softAPdisconnect(true);WiFi.mode(WIFI_STA);apActive=false;}
  if (!linkWasUp) {
    orbitSerial().println("IP: " + WiFi.localIP().toString());
    linkWasUp = true;
  }
  if (!mdns) {
    mdns = MDNS.begin(config.name.c_str());
    if (mdns)
      MDNS.addService("http", "tcp", 80);
  }
  if (!config.knxEnabled || restarting || updating)
    return;
  if (udpActive && tunnel.state() == knxip::State::Stopped) {
    udp.stop();
    udpActive = false;
    needCooldown = true;
    lostAt = now;
  }
  if (!udpActive && (!needCooldown || sensor::elapsed(now, lostAt, SessionCooldown))) {
    boundIp = WiFi.localIP();
    if (!udp.begin(LocalPort))
      return;
    udpActive = true;
    needCooldown = false;
    knxip::Config k;
    IPAddress gateway;
    gateway.fromString(config.gateway);
    k.gateway = {ipNumber(gateway), config.port};
    k.maxTelegramsPerSecond = config.rate;
    if (!tunnel.start(k, {ipNumber(boundIp), LocalPort}, now)) {
      udp.stop();
      udpActive = false;
      lastEvent = "Falha ao iniciar KNX";
    }
  }
}
void pollTunnel(uint32_t now) {
  if (!udpActive || WiFi.status() != WL_CONNECTED)
    return;
  for (unsigned n = 0; n < 8; ++n) {
    int size = udp.parsePacket();
    if (!size)
      break;
    knxip::Endpoint peer = {ipNumber(udp.remoteIP()), udp.remotePort()};
    uint8_t buf[256];
    if (size > int(sizeof(buf))) {
      while (udp.available())
        udp.read(buf, sizeof(buf));
      continue;
    }
    int got = udp.read(buf, sizeof(buf));
    if (got == size)
      tunnel.onDatagram(peer, buf, got, now);
  }
  tunnel.poll(now);
}
void display(uint32_t now) {
  if (!oledOk || !sensor::elapsed(now, lastDisplay, 2000))
    return;
  lastDisplay = now;
  if(apActive&&!WiFi.isConnected()){
    oled->clearDisplay();oled->setTextSize(1);oled->setCursor(0,0);oled->println(apName);oled->println("192.168.4.1");oled->println("Serial: SETUP");oled->display();return;
  }
  oled->clearDisplay();
  oled->setTextSize(1);
  oled->setCursor(0, 0);
  static unsigned page = 0;
  unsigned available[5], count = 0;
  for (unsigned i = 0; i < 5; ++i)
    if (((i < 3 && config.bmeEnabled) ||
         (i >= 3 && config.oneWire >= 0 && !config.rom[i - 3].isEmpty())) && fresh(i, now))
      available[count++] = i;
  if (count) {
    unsigned i = available[page % count];
    ++page;
    oled->println(config.channel[i].name.substring(0, 20));
    // The 128x32 display fits size 2; on 128x64 use size 3 for the
    // shorter measurements, retaining size 2 for pressure in Pa.
    oled->setTextSize(config.oledHeight == 64 && i != 2 ? 3 : 2);
    oled->setCursor(0, config.oledHeight == 64 ? 19 : 12);
    oled->print(readings[i].value, i == 2 ? 0 : 1);
    oled->print(i == 1 ? " %" : i == 2 ? " Pa" : " C");
  } else {
    oled->setTextSize(2);
    oled->setCursor(0, config.oledHeight == 64 ? 20 : 12);
    oled->print("Sem dados");
  }
  oled->display();
}
void scheduleRestart() {
  if(!heatingSafe()){orbitSerial().println("Para o aquecimento antes de reiniciar");return;}
  saveHeatingValues(true);
  tunnel.stop(millis());
  restarting = true;
  restartAt = millis();
}
void scheduleConfigRestart() {
  // The saved configuration may point to a different KNX router. Do not wait
  // for OFF feedback through the old tunnel; startup confirms OFF on the new one.
  tunnel.stop(millis());
  restarting = true;
  restartAt = millis();
}
void sendJson(JsonDocument &d, int code = 200) {
  String s;
  serializeJson(d, s);
  web.sendHeader("Cache-Control", "no-store");
  web.send(code, "application/json", s);
}
void error(int code, const String &msg) {
  DynamicJsonDocument d(512);
  d["error"] = msg;
  sendJson(d, code);
}
bool authenticated() {
  if(adminSession.isEmpty() || web.header("X-Admin-Session")!=adminSession)return false;
  uint32_t now=millis();
  if(uint32_t(now-adminLastAt)>1800000u){adminSession="";return false;}
  adminLastAt=now;
  return true;
}
bool auth() {
  if (authenticated())
    return true;
  error(401,"Inicia sessao nas Configuracoes");
  return false;
}
bool publicMutation() {
  if (web.header("X-CSRF-Token") != csrf) {
    error(403, "Sessao invalida; recarrega a pagina");
    return false;
  }
  return true;
}
bool mutation(){return auth()&&publicMutation();}
bool heatingSafe() {
 if (config.thermostatMode) return true; // Collector was stopped before this mode was saved.
 if (!hc.enabled) return true;
 if (heat.armed || !heat.confirmed(8,false,millis())) return false;
 for (unsigned i=0;i<8;++i) if(heatingLayout.zone[i]>=0&&hc.command[i]&&!heat.confirmed(i,false,millis())) return false;
 return true;
}
String otaBlockReason(){
 if(updating||restarting||configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved)
   return "Dispositivo ocupado; aguarda a operacao em curso";
 if(!heatingSafe())
   return heat.armed?"Desliga o controlo do aquecimento antes de atualizar e aguarda feedback OFF da bomba e dos circuitos":
     "A aguardar feedback OFF da bomba e dos circuitos; o firmware ainda nao foi enviado";
 return "";
}
bool thermostatSafe() {
 return !config.thermostatMode || ((!config.thermostatOn||powerState.paused) && !thermoDemand &&
         !thermoPending && ((thermoSaveOffCommandSent && thermoSaveOffFeedbackSeen)||
                           (powerState.paused&&powerThermoOffSent&&powerThermoOffSeen)) &&
         thermoFeedbackKnown && !thermoReported);
}
uint32_t relayPowerIdentity(unsigned i){
 const auto &r=config.relay[i];
 return device::powerIdentity((String(r.gpio)+":"+String(r.activeLow)+":"+r.commandGroup+":"+r.feedbackGroup).c_str());
}
bool powerOutputsOff(){
 for(unsigned i=0;i<4;i++)if(config.relay[i].enabled&&relays[i].on)return false;
 if(config.thermostatMode){
  uint16_t demand=0;
  if(!sensor::parseGroup(config.thermostatDemandGroup.c_str(),demand))return !config.thermostatOn;
  return tunnel.state()==knxip::State::Connected&&powerThermoOffSent&&powerThermoOffAck&&powerThermoOffSeen&&
         !thermoPending&&thermoFeedbackKnown&&!thermoReported;
 }
 return !hc.enabled||(tunnel.state()==knxip::State::Connected&&heatingSafe());
}
void stopAllPower(){
 if(!powerState.paused){
  powerState.relays=0;
  for(unsigned i=0;i<4;i++){powerState.identity[i]=relayPowerIdentity(i);if(relays[i].on)powerState.relays|=1u<<i;}
 }
 powerState.paused=1;powerStoppedAt=millis();
 for(unsigned i=0;i<4;i++)setRelay(i,false);
 heatingResumePending=false;pumpThermalGuard.cancelResume();heat.stop(millis());heat.external.fill(false);
 // Supersede a queued ON. Late ACKs have another token and cannot validate OFF.
 thermoPendingToken=0;thermoPending=false;thermoDemand=false;thermoDirty=true;thermoFailed=false;
 powerThermoOffSent=powerThermoOffSeen=powerThermoOffAck=false;
}
const char *configSaveStateName() {
  switch(configSavePhase){
    case ConfigSavePhase::Stopping:return "stopping";
    case ConfigSavePhase::Saved:return "saved";
    case ConfigSavePhase::Failed:return "failed";
    default:return "idle";
  }
}
// The map remains in its existing NVS key; general settings retain their
// verified two-file SPIFFS journal. Verify both and undo the map on failure.
struct SettingsStore {
  struct Snapshot { bool exists=false; String body; };
  const Config *next;
  explicit SettingsStore(const Config *value):next(value){}
  bool snapshot(Snapshot &previous) {
    Preferences p;
    if(!p.begin("heating",false))return false;
    previous.exists=p.isKey("layout");
    previous.body=p.getString("layout", "");p.end();
    return !previous.exists || !previous.body.isEmpty();
  }
  bool writeMap(const String &body) {
    Preferences p;
    if(!p.begin("heating",false))return false;
    const bool saved=p.putString("layout",body)==body.length();p.end();
    if(!saved||!p.begin("heating",true))return false;
    const bool verified=p.getString("layout", "")==body;p.end();return verified;
  }
  bool restore(const Snapshot &previous) {
    if(previous.exists)return writeMap(previous.body);
    Preferences p;if(!p.begin("heating",false))return false;
    if(p.isKey("layout"))p.remove("layout");
    const bool removed=!p.isKey("layout");p.end();return removed;
  }
  bool saveGeneral() { return next && saveConfig(*next); }
};
void configSaveLoop(uint32_t now) {
  if(configSavePhase==ConfigSavePhase::Stopping){
    const bool ready=config.thermostatMode?thermostatSafe():heatingSafe();
    if(ready&&pendingHeatingRestart){
      pendingHeatingRestart=false;
      configSavePhase=ConfigSavePhase::Saved;
      configSaveMessage="A reiniciar: saídas OFF confirmadas.";
      configRestartAt=now;
      return;
    }
    if(ready){
      SettingsStore store(pendingGeneralConfig.get());
      const bool combined=bool(pendingGeneralConfig);
      const auto result=settings::commit(store,pendingHeatingBody,combined);
      if(result!=settings::CommitResult::Saved){
        pendingGeneralConfig.reset();pendingHeatingSave=false;pendingHeatingBody="";
        configSavePhase=ConfigSavePhase::Failed;
        configSaveMessage=result==settings::CommitResult::RollbackFailed?
          "Falha ao gravar e repor o mapa anterior. As saídas ficaram paradas; verifica a memória antes de reiniciar.":
          "Falha ao gravar/verificar as configurações. O ESP não vai reiniciar; o mapa anterior foi conservado.";
        orbitSerial().println(configSaveMessage);
        return;
      }
      if(combined)config=*pendingGeneralConfig;
      pendingGeneralConfig.reset();pendingHeatingBody="";pendingHeatingSave=false;
      configSavePhase=ConfigSavePhase::Saved;
      configSaveMessage=combined?
        "Feedback OFF confirmado; configuração e mapa do aquecimento gravados. O ESP vai reiniciar.":
        "Feedback OFF confirmado; mapa do aquecimento gravado. O ESP vai reiniciar.";
      configRestartAt=now;
      orbitSerial().println("Aquecimento: feedback OFF confirmado, mapa gravado e a reiniciar");
      return;
    }
    if(tunnel.state()==knxip::State::Connected)
      configSaveMessage=config.thermostatMode?
        "A aguardar feedback OFF do atuador do termóstato antes de gravar…":
        "A aguardar feedback OFF da bomba e dos circuitos antes de gravar…";
    else
      configSaveMessage="A aguardar ligação KNX para confirmar as saídas OFF…";
    if(pendingHeatingRestart)configSaveMessage="A aguardar confirmação OFF para reiniciar…";
    if(sensor::elapsed(now,configSaveStartedAt,ConfigShutdownTimeoutMs)){
      configSavePhase=ConfigSavePhase::Failed;
      configSaveMessage=tunnel.state()==knxip::State::Connected?
        (config.thermostatMode?
          "Tempo esgotado: não chegou feedback OFF do atuador do termóstato. A configuração não foi gravada.":
          "Tempo esgotado: não chegou confirmação OFF da bomba ou de um circuito. A configuração não foi gravada."):
        "Tempo esgotado sem ligação KNX; não foi possível confirmar as saídas OFF. A configuração não foi gravada.";
      if(pendingHeatingRestart){pendingHeatingRestart=false;configSaveMessage="Reinício cancelado: falta confirmação OFF no KNX.";}
      pendingGeneralConfig.reset();pendingHeatingBody="";pendingHeatingSave=false;
      orbitSerial().println(configSaveMessage);
    }
    return;
  }
  if(configSavePhase==ConfigSavePhase::Saved&&!restarting&&sensor::elapsed(now,configRestartAt,2500))
    scheduleRestart();
}
bool parseHeatConfig(JsonDocument &d, HeatConfig &n, String *why=nullptr, const Config *candidate=nullptr) {
 const Config &settings=candidate?*candidate:config;
 if (!d.containsKey("control")) return true; // migrate mapping-only configuration
 JsonObject c=d["control"];
 if(!c["enabled"].is<bool>())return false;
 n.enabled=c["enabled"]; n.openMs=c["openMs"]|120000u; n.maxAgeMs=c["maxAgeMs"]|300000u;
 n.serviceMs=c["serviceMs"]|900000u; n.pauseMs=c["pauseMs"]|300000u;
 if(n.openMs<1000||n.openMs>600000||n.maxAgeMs<10000||n.maxAgeMs>3600000||
    n.serviceMs<60000||n.serviceMs>86400000||n.pauseMs<60000||n.pauseMs>86400000)return false;
 if(!c["actuators"].is<JsonArray>()||!c["rooms"].is<JsonArray>()||c["actuators"].size()!=9||c["rooms"].size()!=d["zones"].size())return false;
 uint16_t used[84]={}; unsigned count=0;
 auto group=[&](JsonVariant v,uint16_t &g){
   if(v.isNull()){g=0;return true;}
   String text=v.as<String>();
   if(text.isEmpty()){g=0;return true;}
   if(!sensor::parseGroup(text.c_str(),g)||!g)return false;
   for(unsigned i=0;i<count;++i)if(used[i]==g)return false;
   for(const auto&r:settings.relay){uint16_t x;if(r.enabled&&((sensor::parseGroup(r.commandGroup.c_str(),x)&&x==g)||(sensor::parseGroup(r.feedbackGroup.c_str(),x)&&x==g)))return false;}
   for(const auto&r:settings.channel){uint16_t x;if(r.enabled&&sensor::parseGroup(r.group.c_str(),x)&&x==g)return false;}
   for(const auto&in:settings.input){uint16_t x;if(in.enabled&&sensor::parseGroup(in.group.c_str(),x)&&x==g)return false;}
   used[count++]=g;return true;
 };
 for(const char* key:{"globalCommand","globalStatus"})if(c.containsKey(key)&&!c[key].is<const char*>())return false;
 if(!group(c["globalCommand"],n.globalCommand)||!group(c["globalStatus"],n.globalStatus)||
    bool(n.globalCommand)!=bool(n.globalStatus)){
   if(why)*why="Comando geral: indica dois grupos KNX válidos, distintos e exclusivos, ou deixa ambos vazios.";
   return false;
 }
 for(unsigned i=0;i<9;++i)if(!group(c["actuators"][i]["command"],n.command[i])||!group(c["actuators"][i]["feedback"],n.feedback[i]))return false;
 for(unsigned i=0;i<d["zones"].size();++i)if(!group(c["rooms"][i]["enable"],n.enable[i])||!group(c["rooms"][i]["status"],n.status[i])||!group(c["rooms"][i]["temperature"],n.temperature[i])||!group(c["rooms"][i]["setpoint"],n.setpoint[i]))return false;
 for(unsigned i=0;i<d["zones"].size();++i){
   JsonObject r=c["rooms"][i];
   if((r.containsKey("external")&&!r["external"].is<bool>())||(r.containsKey("bmeFallback")&&!r["bmeFallback"].is<bool>()))return false;
   n.external[i]=r["external"]|false;n.bmeFallback[i]=r["bmeFallback"]|false;
   n.margin[i]=r["margin"]|0.3f;
   if((r.containsKey("margin")&&!r["margin"].is<float>())||
      !std::isfinite(n.margin[i])||n.margin[i]<0.1f||n.margin[i]>5){
     if(why) *why="Histerese de «"+d["zones"][i].as<String>()+"»: indica um valor entre 0,1 e 5,0 °C.";
     return false;
   }
 }
 for(unsigned i=0;i<9;++i)if(bool(n.command[i])!=bool(n.feedback[i]))return false;
 if(n.enabled){
   if(!n.command[8]||!n.feedback[8])return false;
   for(unsigned i=0;i<8;++i)if(d["circuits"][i]["zone"].as<int>()>=0&&(!n.command[i]||!n.feedback[i]))return false;
   for(unsigned i=0;i<d["zones"].size();++i)if(!n.enable[i]||!n.status[i]||!n.temperature[i]||!n.setpoint[i])return false;
 }
 return true;
}
void loadHeatingValues() {
  for(unsigned i=0;i<MaxRooms;++i) heatCache[i]={};
  heatCacheDirty=heatCacheUrgent=false;
  Preferences p;
  if(!p.begin("heating",true))return;
  String value=p.isKey("values")?p.getString("values", ""):String();p.end();
  DynamicJsonDocument d(8192);
  if(deserializeJson(d,value)||d["version"]!=1||!d["rooms"].is<JsonArray>())return;
  for(unsigned i=0;i<roomCount;++i){
    auto &c=heatCache[i];c.temperatureGroup=hc.temperature[i];c.setpointGroup=hc.setpoint[i];
    for(JsonObject r:d["rooms"].as<JsonArray>()){
      if(hc.enable[i]&&r["enableGroup"]==hc.enable[i]&&r["enabled"].is<bool>())zoneEnabled[i]=r["enabled"];
      if(c.temperatureGroup&&r["temperatureGroup"]==c.temperatureGroup&&r["temperature"].is<float>()){
        float v=r["temperature"];if(std::isfinite(v)&&v>=-40&&v<=100){c.temperature=v;c.hasTemperature=true;}
      }
      if(c.setpointGroup&&r["setpointGroup"]==c.setpointGroup&&r["setpoint"].is<float>()){
        float v=r["setpoint"];if(std::isfinite(v)&&v>=5&&v<=35){c.setpoint=v;c.hasSetpoint=true;}
      }
    }
    c.restore(hz[i]);
  }
}
void saveHeatingValues(bool force) {
  if(!heatCacheDirty)return;
  uint32_t now=millis();
  if(!force&&!heatCacheUrgent&&heating::age(now,heatCacheSavedAt)<60000)return;
  // Failed writes are rate limited as well; an explicit restart can retry.
  if(!force&&!heatCacheSaveOk&&heating::age(now,heatCacheSavedAt)<60000)return;
  DynamicJsonDocument d(8192);d["version"]=1;
  JsonArray rooms=d.createNestedArray("rooms");
  for(unsigned i=0;i<roomCount;++i){
    auto r=rooms.createNestedObject();const auto &c=heatCache[i];
    r["temperatureGroup"]=hc.temperature[i];r["setpointGroup"]=hc.setpoint[i];r["enableGroup"]=hc.enable[i];r["enabled"]=zoneEnabled[i];
    if(c.hasTemperature)r["temperature"]=c.temperature;
    if(c.hasSetpoint)r["setpoint"]=c.setpoint;
  }
  String value;serializeJson(d,value);Preferences p;
  heatCacheSaveOk=p.begin("heating",false);
  if(heatCacheSaveOk){heatCacheSaveOk=p.putString("values",value)==value.length();p.end();}
  heatCacheSavedAt=now;
  if(heatCacheSaveOk){heatCacheDirty=false;heatCacheUrgent=false;}
  else orbitSerial().println("Aquecimento: falha ao guardar ultimos valores KNX");
}
String heatingBlockReason() {
  if(!hc.enabled)return "Ativa a configuracao KNX do aquecimento e guarda.";
  if(tunnel.state()!=knxip::State::Connected)return "A aguardar ligacao KNX.";
  if(heat.fault){
    String detail;
    if(heat.faultOutput>=0){unsigned i=unsigned(heat.faultOutput);
      detail=(i==8?String("Bomba"):String("Circuito ")+String(i+1))+" (comando "+groupText(hc.command[i])+", feedback "+groupText(hc.feedback[i])+")";
    }
    using F=heating::Runtime::Failure;
    switch(heat.failure){
      case F::FeedbackTimeout:return "Falha: "+detail+" sem confirmacao em 30 s. Verifica o atuador e usa Reler valores KNX.";
      case F::Transport:return "Falha no envio KNX: "+detail+". Verifica a ligacao.";
      case F::LinkLost:return "Falha: ligacao KNX interrompida. Confirma as saidas OFF e reativa o controlo.";
      case F::PathLost:return "Falha: perdeu-se o feedback ON dos circuitos com a bomba comandada ON.";
      case F::UnexpectedPump:return "Falha: bomba ligada externamente; foi pedido OFF. Confirma o estado e reativa.";
      default:break;
    }
  }
  if(pumpThermalGuard.paused()){
    const uint32_t left=pumpThermalGuard.remainingMs(millis());
    const uint32_t minutes=(left+59999UL)/60000UL;
    if(pumpThermalGuard.reason()==heating::ThermalPauseReason::ColdSupply)
      return "Protecao termica: agua de entrada abaixo de "+String(config.pumpColdLimitC,1)+" °C. Retoma em "+String(minutes)+" min.";
    return "Protecao termica: agua de retorno acima de "+String(config.pumpReturnLimitC,1)+" °C durante "+String(config.pumpReturnAboveMin)+" min. Retoma em "+String(minutes)+" min.";
  }
  if(!heat.confirmed(8,false,millis())&&!heat.armed)
    return "A aguardar feedback OFF da bomba em "+groupText(hc.feedback[8])+" (comando "+groupText(hc.command[8])+").";
  if(!heat.armed)for(unsigned i=0;i<8;++i)if(heat.active(i)&&!heat.confirmed(i,false,millis()))
    return "A aguardar feedback OFF do circuito "+String(i+1)+" em "+groupText(hc.feedback[i])+".";
  if(!heat.armed)return "Pronto. Carrega em Ativar controlo e escolhe as divisoes.";
  return "Controlo ativo.";
}
bool requestHeatingControl(bool on, bool allRooms, String& why) {
 if(config.thermostatMode||!hc.enabled||updating||restarting||
    configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved){
   why="Aquecimento indisponivel neste modo";return false;
 }
 const auto result=heating::requestControl(heat,heatingRequested,heatingResumePending,on,
   powerState.paused,pumpThermalGuard.paused(),millis(),persistHeatingRequest,
   []{pumpThermalGuard.cancelResume();});
 globalStatusDirty=true;
 if(result!=heating::RequestResult::Accepted){
   why=result==heating::RequestResult::StorageFailure?"Falha ao guardar o estado do aquecimento":
     powerState.paused?"Liga primeiro o comando geral":heatingBlockReason();
   return false;
 }
 if(allRooms)for(unsigned i=0;i<roomCount;++i){
   zoneEnabled[i]=on;zoneMode[i]=on?0:1;roomStatusDirty[i]=true;
   heatCacheDirty=heatCacheUrgent=true;
 }
 for(unsigned i=0;i<roomCount;++i)roomStatusDirty[i]=true;
 return true;
}
void heatingTelegram(const knxip::Telegram &t) {
 if(!hc.enabled)return;
 if(t.group&&t.group==hc.globalCommand&&t.operation==knxip::Operation::Write){
   bool on;String why;
   if(t.asBool(on)){
     if(requestHeatingControl(on,true,why))orbitSerial().println(on?"KNX: aquecimento geral ON; divisões em automático":"KNX: aquecimento geral OFF");
     else orbitSerial().println("KNX: comando geral recusado: "+why);
   }
   return;
 }
 if(t.operation==knxip::Operation::Read){
   if(hc.globalCommand&&t.group==hc.globalCommand)globalReadCommand=true;
   if(hc.globalStatus&&t.group==hc.globalStatus)globalReadStatus=true;
 }
 uint32_t now=millis();bool b;
 if(t.operation!=knxip::Operation::Read){
  for(unsigned i=0;i<9;++i)if(heat.active(i)&&t.group==hc.feedback[i]&&t.asBool(b)){
   if(powerState.paused)heat.reportWhileOff(i,b,now);else heat.report(i,b,now);
   if(i==8)observePumpHistory(b?pumphistory::On:pumphistory::Off);
  }
  for(unsigned i=0;i<roomCount;++i){
   if(t.group==hc.enable[i]&&t.asBool(b)){zoneEnabled[i]=b;if(zoneMode[i]!=0)zoneMode[i]=b?2:1;roomStatusDirty[i]=true;heatCacheDirty=heatCacheUrgent=true;}
   if(!t.compact&&t.size==2){
    uint16_t raw=(uint16_t(t.data[0])<<8)|t.data[1];
    int mantissa=raw&2047;if(raw&32768)mantissa-=2048;
    float v=0.01f*mantissa*(1u<<((raw>>11)&15));
    if(raw==0x7fff){if(t.group==hc.temperature[i])hz[i].valid=false;if(t.group==hc.setpoint[i]){setpointReceived[i]=true;hz[i].setpointValid=false;if(heatCache[i].hasSetpoint){heatCache[i].hasSetpoint=false;heatCacheDirty=heatCacheUrgent=true;}}continue;}
    if(t.group==hc.temperature[i]){hz[i].temperature=v;hz[i].receivedAt=now;hz[i].valid=v>=-40&&v<=100;
      if(hz[i].valid){auto &c=heatCache[i];if(!c.hasTemperature||c.temperature!=v){heatCacheUrgent|=!c.hasTemperature;heatCacheDirty=true;c.temperature=v;c.hasTemperature=true;}}
    }
    if(t.group==hc.setpoint[i]){setpointReceived[i]=true;hz[i].setpoint=v;hz[i].setpointValid=v>=5&&v<=35;
      auto &c=heatCache[i];if(c.hasSetpoint!=hz[i].setpointValid||(hz[i].setpointValid&&c.setpoint!=v)){c.hasSetpoint=hz[i].setpointValid;c.setpoint=v;heatCacheDirty=heatCacheUrgent=true;}
    }
   }
  }
 }else for(unsigned i=0;i<roomCount;++i){if(t.group==hc.status[i])roomReadStatus[i]=true;if(t.group==hc.enable[i])roomReadCommand[i]=true;}
}
void heatingLoop(uint32_t now) {
 saveHeatingValues();
 if(config.thermostatMode)return;
 if(!hc.enabled)return;
 bool link=tunnel.state()==knxip::State::Connected;
 for(unsigned i=0;i<roomCount;++i){
  hz[i].source=heating::TemperatureSource::Knx;hz[i].hysteresis=2*hc.margin[i];hz[i].maxAgeMs=hc.maxAgeMs;
  heating::defaultSetpoint(hz[i],setpointReceived[i],now,bootAt);
  effective[i]=heating::selectTemperature(hz[i],hc.bmeFallback[i],readings[0].value,
    config.bmeEnabled&&fresh(0,now),readings[0].at,now,bootAt);
 }

 heating::ThermalGuardOptions thermalOptions;
 thermalOptions.coldSupplyEnabled=config.pumpColdGuardEnabled;
 thermalOptions.coldSupplyLimitC=config.pumpColdLimitC;
 thermalOptions.coldSupplyPauseMs=uint32_t(config.pumpColdPauseMin)*60000UL;
 thermalOptions.hotReturnEnabled=config.pumpReturnGuardEnabled;
 thermalOptions.hotReturnLimitC=config.pumpReturnLimitC;
 thermalOptions.hotReturnAboveMs=uint32_t(config.pumpReturnAboveMin)*60000UL;
 thermalOptions.hotReturnPauseMs=uint32_t(config.pumpReturnPauseMin)*60000UL;
 const bool wasThermallyPaused=pumpThermalGuard.paused();
 if(powerState.paused){pumpThermalGuard.cancelResume();heat.stop(now);heat.external.fill(false);}
 const bool thermalPause=pumpThermalGuard.update(heat,now,
   config.oneWire>=0&&fresh(3,now),readings[3].value,
   config.oneWire>=0&&fresh(4,now),readings[4].value,thermalOptions);
 if(thermalPause&&!wasThermallyPaused){
   const char *reason=pumpThermalGuard.reason()==heating::ThermalPauseReason::ColdSupply?"agua de entrada fria":"agua de retorno quente";
   orbitSerial().println(String("Protecao termica: ")+reason+"; circuito e bomba parados");
 }
 if(!thermalPause&&wasThermallyPaused&&heat.armed)
   orbitSerial().println("Protecao termica: pausa concluida; controlo retomado");
 const bool controlDemandAllowed=heat.armed||(thermalPause&&pumpThermalGuard.resumeArmed());
 for(unsigned i=0;i<roomCount;++i)
  zoneDemand[i]=heating::roomDemand(controlDemandAllowed,zoneMode[i],zoneEnabled[i],hc.external[i],effective[i],now,zoneDemand[i]);
 for(unsigned i=0;i<8;++i)heat.demand[i]=!thermalPause&&heatingLayout.zone[i]>=0&&zoneDemand[heatingLayout.zone[i]];
 if(thermalPause)heat.external.fill(false); // A thermal pause closes every collector path.
 heat.openMs=hc.openMs;heat.serviceMs=hc.serviceMs;heat.pauseMs=hc.pauseMs;heat.tick(now,link);
 // A reboot never replays ON commands. The normal OFF/feedback sequence must
 // finish before restoring the operator's request. A safety fault cancels it.
 if(!powerState.paused&&heat.fault&&heatingRequested&&!(heatingResumePending&&heat.failure==heating::Runtime::Failure::UnexpectedPump)){
   heatingRequested=heatingResumePending=false;
   if(!persistHeatingRequest(false))orbitSerial().println("Aquecimento: falha ao guardar estado OFF");
 }
 if(!powerState.paused&&heatingResumePending&&!thermalPause&&configSavePhase!=ConfigSavePhase::Stopping&&
    configSavePhase!=ConfigSavePhase::Saved&&heat.resumeOnBoot(heatingResumePending,now)){
   heatingResumePending=false;
   for(unsigned i=0;i<roomCount;++i)roomStatusDirty[i]=true;
   orbitSerial().println("Aquecimento: controlo retomado apos confirmar saidas OFF");
 }
 static bool pumpOnConfirmed=false;
 const bool confirmedOn=heat.confirmed(heating::Runtime::Pump,true,now);
 if(confirmedOn&&!pumpOnConfirmed)orbitSerial().println("Bomba: feedback ON KNX confirmado");
 pumpOnConfirmed=confirmedOn;
 if(!heat.armed&&!thermalPause)for(unsigned i=0;i<roomCount;++i)zoneDemand[i]=false;
 static bool hadFault=false;
 if(heat.fault&&!hadFault)orbitSerial().println("Aquecimento: "+heatingBlockReason());
 hadFault=heat.fault;
 static bool lastGlobal=false;
 const bool globalOn=heatingRequested&&!powerState.paused;
 if(globalOn!=lastGlobal){lastGlobal=globalOn;globalStatusDirty=true;}
 if(!link)return;
 uint8_t globalValue=globalOn?1:0;
 if(globalReadCommand&&hc.globalCommand&&tunnel.respond(hc.globalCommand,&globalValue,1,true)==knxip::Result::Queued)globalReadCommand=false;
 if(globalReadStatus&&hc.globalStatus&&tunnel.respond(hc.globalStatus,&globalValue,1,true)==knxip::Result::Queued)globalReadStatus=false;
 if(globalStatusDirty&&hc.globalStatus&&tunnel.writeBool(hc.globalStatus,globalOn)==knxip::Result::Queued)globalStatusDirty=false;
 for(unsigned i=0;i<roomCount;++i){
   uint8_t value=zoneEnabled[i];
   if(roomReadCommand[i]&&hc.enable[i]&&tunnel.respond(hc.enable[i],&value,1,true)==knxip::Result::Queued)roomReadCommand[i]=false;
   if(roomReadStatus[i]&&hc.status[i]&&tunnel.respond(hc.status[i],&value,1,true)==knxip::Result::Queued)roomReadStatus[i]=false;
   if(roomStatusDirty[i]&&hc.status[i]&&tunnel.writeBool(hc.status[i],value)==knxip::Result::Queued)roomStatusDirty[i]=false;
 }
 // Limit heating traffic and enqueue pump before valve commands.
 if(heating::age(now,heatSend)>=200){
  int next=heat.nextCommand(now);
  if(next>=0){unsigned i=unsigned(next);auto &a=heat.output[i];
   if(hc.command[i]&&tunnel.writeBool(hc.command[i],a.command,heatToken+1)==knxip::Result::Queued){heatPending[i]=++heatToken;a.sent=true;a.acknowledged=false;a.changed=now;heatSend=now;}
  }
 }
 if(heating::age(now,heatPoll)>=500){
  // A command may need one read of its own feedback. Never scan periodically.
  for(unsigned k=0;k<9;++k){
   unsigned i=(k+8)%9;
   if(!heat.active(i)){heatFeedbackRead[i]=false;continue;}
   if(!heatFeedbackRead[i])continue;
   if(heat.confirmed(i,heat.output[i].command,now)){heatFeedbackRead[i]=false;continue;}
   if(tunnel.read(hc.feedback[i])==knxip::Result::Queued){heatFeedbackRead[i]=false;heatPoll=now;}
   return;
  }
  if(!heatReadSweep.remaining)return;
  unsigned i=heatReadSweep.index;
  uint16_t g=i<9?hc.feedback[i]:i<9+roomCount?hc.temperature[i-9]:i<9+2*roomCount?hc.setpoint[i-9-roomCount]:hc.enable[i-9-2*roomCount];
  if(i<9&&!heat.active(i))g=0;
  if(!g||tunnel.read(g)==knxip::Result::Queued){heatReadSweep.complete();heatPoll=now;}
 }

}
void heatingJson(JsonDocument &d, bool includeConfig=true) {
  d["outputsEnabled"] = hc.enabled&&!config.thermostatMode;
  d["canArm"]=hc.enabled&&!config.thermostatMode&&!pumpThermalGuard.paused()&&
    configSavePhase!=ConfigSavePhase::Stopping&&configSavePhase!=ConfigSavePhase::Saved&&heat.canArm(millis());d["faultOutput"]=heat.faultOutput;
  d["armed"]=heat.armed;d["controlRequested"]=heatingRequested;d["resumePending"]=heatingResumePending;d["fault"]=heat.fault;d["controlMessage"]=heatingBlockReason();d["valuesSaved"]=heatCacheSaveOk&&!heatCacheDirty;
  JsonObject control;
  if(includeConfig){control=d.createNestedObject("control");control["enabled"]=hc.enabled;control["globalCommand"]=hc.globalCommand?groupText(hc.globalCommand):"";control["globalStatus"]=hc.globalStatus?groupText(hc.globalStatus):"";control["openMs"]=hc.openMs;control["maxAgeMs"]=hc.maxAgeMs;control["serviceMs"]=hc.serviceMs;control["pauseMs"]=hc.pauseMs;
    JsonArray aa=control.createNestedArray("actuators");
    for(unsigned i=0;i<9;++i){auto a=aa.createNestedObject();a["command"]=hc.command[i]?groupText(hc.command[i]):"";a["feedback"]=hc.feedback[i]?groupText(hc.feedback[i]):"";}}
  JsonArray rr=includeConfig?control.createNestedArray("rooms"):d.createNestedArray("rooms");
  for(unsigned i=0;i<roomCount;++i){auto r=rr.createNestedObject();if(includeConfig){r["enable"]=hc.enable[i]?groupText(hc.enable[i]):"";r["status"]=hc.status[i]?groupText(hc.status[i]):"";r["temperature"]=hc.temperature[i]?groupText(hc.temperature[i]):"";r["setpoint"]=hc.setpoint[i]?groupText(hc.setpoint[i]):"";r["external"]=hc.external[i];r["bmeFallback"]=hc.bmeFallback[i];r["margin"]=hc.margin[i];}r["hasSetpoint"]=hc.setpoint[i]!=0;r["source"]=effective[i].valid?(effective[i].source==heating::TemperatureSource::Bme280?"BME local":"KNX"):"recurso / aguarda leitura";r["valid"]=effective[i].fresh(millis());r["value"]=effective[i].valid?effective[i].temperature:20;r["temperatureKnown"]=true;r["temperatureFresh"]=effective[i].valid;r["defaultTemperature"]=!effective[i].valid;r["setpointKnown"]=hz[i].setpointValid;r["target"]=hz[i].setpoint;r["setpointPending"]=setpointPending[i]!=0;r["setpointFailed"]=setpointFailed[i];r["mode"]=zoneMode[i];r["autoFault"]=zoneMode[i]==0&&(!heat.connected||heat.fault||(!hc.external[i]&&!effective[i].fresh(millis())));r["autoFaultReason"]=(!heat.connected||heat.fault)?"Controlo KNX bloqueado":"A aguardar temperatura ou setpoint";r["enabled"]=zoneEnabled[i];r["demand"]=zoneDemand[i];}
  auto state=[](unsigned i)->const char*{const auto&a=heat.output[i];if(!hc.enabled)return "desativado";if(!heat.active(i))return "nao utilizado";if(a.sent&&!heat.confirmed(i,a.command,millis())&&!(i<8&&heat.external[i]))return heating::age(millis(),a.changed)>=heat.timeoutMs?"sem confirmação":"pendente";if(!a.known)return "desconhecido";return a.reported?"ligado":"desligado";};
  d["pumpState"] = state(8);
  const auto phase=heat.pumpPhase(millis());
  const uint32_t now=millis();
  const auto thermalReason=pumpThermalGuard.reason();
  const bool thermalPause=pumpThermalGuard.paused();
  d["thermalPause"]=thermalPause;
  d["thermalReason"]=thermalReason==heating::ThermalPauseReason::ColdSupply?"cold-supply":thermalReason==heating::ThermalPauseReason::HotReturn?"hot-return":"none";
  d["pumpPhase"]=thermalPause?(thermalReason==heating::ThermalPauseReason::ColdSupply?"thermal-cold":"thermal-return"):
    phase==heating::Runtime::PumpPhase::Waiting?"waiting":phase==heating::Runtime::PumpPhase::Service?"service":phase==heating::Runtime::PumpPhase::Pause?"pause":"idle";
  d["pumpRemainingMs"]=thermalPause?pumpThermalGuard.remainingMs(now):heat.phaseRemaining(now);
  d["pumpPhaseTotalMs"]=thermalPause?pumpThermalGuard.durationMs():phase==heating::Runtime::PumpPhase::Waiting?heat.openMs:phase==heating::Runtime::PumpPhase::Service?heat.serviceMs:phase==heating::Runtime::PumpPhase::Pause?heat.pauseMs:0;
  JsonArray zones = d.createNestedArray("zones");
  for (unsigned i=0;i<roomCount;++i) zones.add(heatingZones[i]);
  JsonArray circuits = d.createNestedArray("circuits");
  for (unsigned i = 0; i < 8; ++i) {
    JsonObject item = circuits.createNestedObject();
    item["position"] = int(heatingLayout.position[i]);
    item["zone"] = int(heatingLayout.zone[i]);
    item["state"] = state(i);
    item["openingRemainingMs"] = heat.pathConfirmed(i,millis()) && !heat.pathReady(i,millis()) && (heat.demand[i]||heat.external[i]) ? heat.openMs-heating::age(millis(),heat.output[i].onSince) : 0;
  }
}
bool parseHeating(JsonDocument &d, heating::RuntimeLayout &layout, String names[MaxRooms]) {
  if (!d["zones"].is<JsonArray>() || d["zones"].size() > MaxRooms ||
      !d["circuits"].is<JsonArray>() || (d["circuits"].size() != 8 && d["circuits"].size()!=7))
    return false;
  for (unsigned i = 0; i < d["zones"].size(); ++i) {
    if (!d["zones"][i].is<const char *>()) return false;
    names[i] = d["zones"][i].as<String>();
    names[i].trim();
    if (names[i].length() < 1 || names[i].length() > 32) return false;
  }
  for (unsigned i = 0; i < d["circuits"].size(); ++i) {
    JsonObject item = d["circuits"][i];
    if (!item["position"].is<int>() || !item["zone"].is<int>()) return false;
    int position = item["position"], zone = item["zone"];
    if (position < -1 || position >= 8 || zone < -1 || zone >= int(d["zones"].size()))
      return false;
    layout.position[i] = position;
    layout.zone[i] = zone;
  }
  if(d["circuits"].size()==7)layout.position[7]=-1;
  return layout.valid(d["zones"].size());
}
void loadHeating() {
  Preferences p;
  if (!p.begin("heating", true)) return;
  String serialized = p.getString("layout", "");
  p.end();
  if (serialized.isEmpty()) return;
  DynamicJsonDocument d(16384);
  if (deserializeJson(d, serialized)) return;
  heating::RuntimeLayout next;
  String names[MaxRooms];
  HeatConfig control;
  if (!parseHeating(d, next, names)||!parseHeatConfig(d,control)) return;
  hc=control;roomCount=d["zones"].size();
  heatingLayout = next;
  heat.configure(heatingLayout);
  for (unsigned i = 0; i < d["zones"].size(); ++i) heatingZones[i] = names[i];
}
void setupWeb() {
  const char *headers[] = {"X-CSRF-Token","X-Admin-Session","X-Firmware-Size"};
  web.collectHeaders(headers, 3);
  auto serveUi = [] {
    web.sendHeader("Cache-Control", "no-store");
    web.sendHeader("X-Frame-Options", "DENY");
    web.send_P(200, "text/html; charset=utf-8", WEB_UI);
  };
  web.on("/", HTTP_GET, serveUi);
  web.on("/config.html", HTTP_GET, serveUi);
  web.on("/api/history", HTTP_GET, [] {
    DynamicJsonDocument d(65536);time_t now=time(nullptr);bool synced=historyTimeSynced(now);
    d["synced"]=synced;d["storage"]=historyStorage;JsonArray rows=d.createNestedArray("records");
    if(synced)for(unsigned i=0;i<historyData.count;i++){const auto &r=historyData.records[i];if(!history::visible(r.time,uint32_t(now)))continue;
      JsonArray a=rows.createNestedArray();a.add(r.time);for(unsigned j=0;j<5;++j){int16_t v=j==3?history::Missing:r.value[j];if(v==history::Missing)a.add(nullptr);else if(j==4)a.add(v);else a.add(float(v)/100.0f);}}
    JsonArray events=d.createNestedArray("pumpEvents");
    if(synced)for(unsigned i=0;i<pumpHistory.count;++i){
      const auto&e=pumpHistory.events[i];if(e.time>uint32_t(now))continue;
      auto row=events.createNestedArray();row.add(e.time);row.add(e.state);
    }
    d["pumpObservedUntil"]=pumpHistory.observedUntil;
    if(d.overflowed()){error(500,"Historico demasiado grande");return;}sendJson(d);
  });
  web.on("/api/history/time", HTTP_POST, [] {
    if(!publicMutation())return;
    time_t current=time(nullptr);
    if(historyTimeSynced(current)){web.send(200,"application/json","{\"synced\":true}");return;}
    StaticJsonDocument<128> d;if(deserializeJson(d,web.arg("plain"))||!d["time"].is<uint32_t>()){error(400,"Hora invalida");return;}
    uint32_t t=d["time"];if(t<history::MinTime||t>4102444800UL){error(400,"Hora invalida");return;}
    timeval tv{time_t(t),0};if(settimeofday(&tv,nullptr)!=0){error(500,"Falha ao definir hora");return;}
    web.send(200,"application/json","{\"synced\":true}");
  });
  web.on("/api/heating/layout", HTTP_GET, [] {
    if(!auth())return;
    DynamicJsonDocument d(16384);
    heatingJson(d);
    sendJson(d);
  });
  web.on("/api/heating/status",HTTP_GET,[]{
    DynamicJsonDocument d(12288);heatingJson(d,false);sendJson(d);
  });
  web.on("/api/heating/layout", HTTP_POST, [] {
    if (!mutation()) return;
    if (config.thermostatMode) { error(409,"Muda para o modo de piso radiante antes de configurar o coletor");return; }
    if (updating || restarting || configSavePhase==ConfigSavePhase::Stopping || configSavePhase==ConfigSavePhase::Saved) { error(409, "Dispositivo ocupado"); return; }
    String body = web.arg("plain");
    if (body.length() > 16384) { error(413, "Mapa demasiado grande"); return; }
    DynamicJsonDocument d(16384);
    if (deserializeJson(d, body)) { error(400, "JSON invalido"); return; }
    heating::RuntimeLayout next;
    String names[MaxRooms];
    HeatConfig control;
    for(unsigned i=0;i<roomCount;++i)if(setpointPending[i]){error(409,"Aguarda confirmacao do setpoint KNX antes de alterar as divisoes");return;}
    if (!parseHeating(d, next, names)) {
      error(400, "Divisao, circuito ou posicao repetida/invalida"); return;
    }
    String why;
    if (!parseHeatConfig(d,control,&why)) {
      if(why.isEmpty()) why="Configuracao do aquecimento invalida. Verifica os tempos e os grupos KNX (em falta, invalidos ou repetidos).";
      error(400,why);return;
    }
    pendingGeneralConfig.reset();
    pendingHeatingBody=body;
    pendingHeatingSave=true;
    configSavePhase=ConfigSavePhase::Stopping;
    configSaveStartedAt=millis();
    configSaveMessage="A parar a bomba e os circuitos; a aguardar feedback OFF antes de gravar o mapa…";
    pumpThermalGuard.cancelResume();
    heat.stop(configSaveStartedAt);
    StaticJsonDocument<256> response;
    response["pending"]=true;
    response["state"]="stopping";
    response["message"]=configSaveMessage;
    sendJson(response,202);
  });
  web.on("/api/restart", HTTP_POST, [] {
    if(!mutation())return;
    if(updating||restarting||configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved){error(409,"Dispositivo ocupado");return;}
    if(!thermostatSafe()){error(409,"Para o termóstato e aguarda feedback OFF antes de reiniciar");return;}
    if(!heatingSafe()){
      pendingHeatingSave=false;pendingHeatingRestart=true;
      configSavePhase=ConfigSavePhase::Stopping;configSaveStartedAt=millis();
      configSaveMessage="A aguardar confirmação OFF para reiniciar…";
      heatingResumePending=false;
      pumpThermalGuard.cancelResume();heat.stop(configSaveStartedAt);
      web.send(202,"application/json","{\"pending\":true}");return;
    }
    web.send(200,"application/json","{\"restarting\":true}");scheduleRestart();
  });
  web.on("/api/power",HTTP_POST,[]{
    if(!publicMutation())return;
    if(updating||restarting||configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved){error(409,"Operacao em curso");return;}
    StaticJsonDocument<128>d;
    if(web.arg("plain").length()>128||deserializeJson(d,web.arg("plain"))||!d["enabled"].is<bool>()){error(400,"Comando invalido");return;}
    const bool enabled=d["enabled"];
    if(!enabled){stopAllPower();if(!savePowerState(powerState)){error(500,"Paragem pedida, mas o estado OFF nao ficou guardado. Repete antes de reiniciar.");return;}}
    else if(powerState.paused){
      if(!powerOutputsOff()){error(409,"Aguarda a confirmacao OFF das saidas");return;}
      if(!config.thermostatMode&&hc.enabled&&heatingRequested&&(pumpThermalGuard.paused()||!heat.canArm(millis()))){error(409,heatingBlockReason());return;}
      device::PowerState next=powerState;next.paused=0;
      if(!savePowerState(next)){error(500,"Nao foi possivel guardar; saidas continuam paradas");return;}
      powerState=next;
      if(!config.thermostatMode&&hc.enabled&&heatingRequested){heat.arm(millis());heatingResumePending=false;}
      thermoDirty=true;thermoFailed=false;
      for(unsigned i=0;i<4;i++)if(config.relay[i].enabled&&powerState.restoreRelay(i,relayPowerIdentity(i)))setRelay(i,true);
    }
    orbitSerial().println(enabled?"Comando geral: ligado; retoma protegida":"Comando geral: OFF persistido; a confirmar saidas");
    web.send(200,"application/json","{\"accepted\":true}");
  });
  web.on("/api/heating/control",HTTP_POST,[]{
    if(!publicMutation())return;
    if(config.thermostatMode||!hc.enabled||updating||restarting||configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved){error(409,"Aquecimento indisponivel neste modo");return;}
    StaticJsonDocument<256>d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))){error(400,"Pedido invalido");return;}
    String action=d["action"]|"";
    if(action=="refresh"){heatReadSweep.start(roomCount);heatPoll=millis()-500;}
    else if(action=="stop"||action=="arm"){
      String why;if(!requestHeatingControl(action=="arm",false,why)){error(409,why);return;}
    }
    else if(action=="room"&&heat.armed&&d["index"].is<unsigned>()&&d["mode"].is<int>()){
      unsigned i=d["index"];int mode=d["mode"];if(i>=roomCount||mode<0||mode>2){error(400,"Divisao/modo invalido");return;}zoneMode[i]=mode;zoneEnabled[i]=mode!=1;roomStatusDirty[i]=true;heatCacheDirty=heatCacheUrgent=true;
    }else{error(409,"Ativa primeiro o controlo");return;}
    web.send(200,"application/json","{\"ok\":true}");
  });
  web.on("/api/heating/setpoint",HTTP_POST,[]{
    if(!publicMutation())return;
    if(config.thermostatMode||!hc.enabled||updating||restarting||tunnel.state()!=knxip::State::Connected){error(409,"Ligacao KNX indisponivel neste modo");return;}
    StaticJsonDocument<256> d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))||!d["index"].is<unsigned>()||(!d["value"].is<float>()&&!d["value"].is<int>())){
      error(400,"Indica divisao e temperatura");return;
    }
    unsigned i=d["index"];float value=d["value"];
    if(i>=roomCount||!hc.setpoint[i]||!std::isfinite(value)||value<5||value>30||std::fabs(value*2-std::round(value*2))>0.001f){
      error(400,"Setpoint invalido ou sem grupo KNX");return;
    }
    uint8_t bytes[2];
    if(!sensor::encodeDpt9(value,bytes)){error(400,"Setpoint fora do intervalo KNX");return;}
    uint32_t token=0x80000000u|(++setpointSerial&0x7fffffffu);
    if(tunnel.write(hc.setpoint[i],bytes,2,false,token)!=knxip::Result::Queued){error(503,"Fila KNX indisponivel; tenta novamente");return;}
    setpointPending[i]=token;setpointFailed[i]=false;
    hz[i].setpoint=value;hz[i].setpointValid=true;setpointReceived[i]=true;
    heatCache[i].setpointGroup=hc.setpoint[i];heatCache[i].setpoint=value;heatCache[i].hasSetpoint=true;
    heatCacheDirty=heatCacheUrgent=true;saveHeatingValues(true);
    if(!heatCacheSaveOk){error(500,"KNX em fila mas falhou gravar na NVS");return;}
    StaticJsonDocument<128> response;response["queued"]=true;response["value"]=value;sendJson(response);
  });
  web.on("/api/admin/login",HTTP_POST,[]{
    uint32_t now=millis();
    if(adminBlockedUntil&&int32_t(now-adminBlockedUntil)<0){error(429,"Aguarda antes de tentar novamente");return;}
    StaticJsonDocument<256>d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))||!d["username"].is<const char*>()||!d["password"].is<const char*>()){
      error(400,"Credenciais invalidas");return;
    }
    const char *password=d["password"].as<const char*>();
    bool valid=strcmp(password,config.adminPassword.c_str())==0;
    if(strcmp(d["username"].as<const char*>(),"admin")||!valid){
      if(++adminFailures>=5){adminBlockedUntil=now+30000;adminFailures=0;}
      error(401,"Utilizador ou palavra-passe incorretos");return;
    }
    orbitSerial().println("AUDIT: login administrador");adminFailures=0;adminBlockedUntil=0;adminSession=randomSecret();adminLastAt=now;
    StaticJsonDocument<128> response;response["session"]=adminSession;sendJson(response);
  });
  web.on("/api/network/scan",HTTP_GET,[]{
    if(!auth())return;
    int count=WiFi.scanComplete();DynamicJsonDocument d(4096);
    if(count==WIFI_SCAN_FAILED){WiFi.scanNetworks(true);d["pending"]=true;}
    else if(count==WIFI_SCAN_RUNNING)d["pending"]=true;
    else{d["pending"]=false;auto a=d.createNestedArray("networks");for(int i=0;i<count&&i<24;++i){auto o=a.createNestedObject();o["ssid"]=WiFi.SSID(i);o["rssi"]=WiFi.RSSI(i);}WiFi.scanDelete();}
    sendJson(d);
  });
  web.on("/api/admin/logout",HTTP_POST,[]{if(!mutation())return;adminSession="";web.send(200,"application/json","{}");});
  web.on("/api/admin/password",HTTP_POST,[]{
    if(!mutation())return;
    StaticJsonDocument<256>d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))||!d["password"].is<const char*>()){error(400,"Password invalida");return;}
    String pass=d["password"];if(pass.length()<10||pass.length()>63){error(400,"Password: 10 a 63 caracteres");return;}
    if(updating||restarting||configSavePhase==ConfigSavePhase::Stopping||configSavePhase==ConfigSavePhase::Saved){error(409,"Dispositivo ocupado");return;}
    Config next=config;next.adminPassword=pass;if(!saveConfig(next)){error(500,"Falha ao guardar");return;}config=next;adminSession="";orbitSerial().println("AUDIT: password de administrador alterada");web.send(200,"application/json","{}");
  });
  web.on("/api/diagnostics",HTTP_GET,[]{
    if(!auth())return;
    DynamicJsonDocument d(16384);d["logs"]=orbitSerial().snapshot();d["version"]=FirmwareVersion;d["build"]=__DATE__ " " __TIME__;d["freeHeap"]=ESP.getFreeHeap();d["uptime"]=millis()/1000;d["sdAvailable"]=false;auto a=d.createNestedArray("telegrams");for(unsigned i=0;i<logCount;++i)a.add(logs[(logNext+MaxLogs-logCount+i)%MaxLogs]);sendJson(d);
  });
  web.on("/api/config", HTTP_GET, [] {
    if (!auth()) return;
    DynamicJsonDocument d(12288), c(10240);
    configJson(config, c, false);
    d["config"].set(c.as<JsonObject>());
    d["csrf"] = csrf;
    sendJson(d);
  });
  web.on("/api/config/save-status",HTTP_GET,[]{
    if(!auth())return;
    StaticJsonDocument<512>d;
    d["state"]=configSaveStateName();
    d["message"]=configSaveMessage;
    if(configSavePhase==ConfigSavePhase::Stopping)
      d["remainingMs"]=sensor::elapsed(millis(),configSaveStartedAt,ConfigShutdownTimeoutMs)?0:
        ConfigShutdownTimeoutMs-uint32_t(millis()-configSaveStartedAt);
    sendJson(d);
  });
  web.on("/api/config", HTTP_POST, [] {
    if (!mutation())
      return;
    if (updating || restarting || configSavePhase==ConfigSavePhase::Stopping || configSavePhase==ConfigSavePhase::Saved) {
      error(409, "Dispositivo ocupado");
      return;
    }
    String body = web.arg("plain");
    if (body.length() > 26000) {
      error(413, "Configuracao demasiado grande");
      return;
    }
    DynamicJsonDocument d(28672);
    if (deserializeJson(d, body)) {
      error(400, "JSON invalido");
      return;
    }
    Config next;
    String why;
    if (!parseConfig(d, config, next, why)) {
      error(400, why);
      return;
    }
    for(unsigned i=0;i<roomCount;++i)if(setpointPending[i]){error(409,"Aguarda confirmacao do setpoint KNX");return;}
    if(d.containsKey("heating")){
      if(config.thermostatMode||next.thermostatMode){error(409,"Guarda o mapa em modo de piso radiante");return;}
      if(!d["heating"].is<JsonObject>()){error(400,"Mapa do aquecimento invalido");return;}
      DynamicJsonDocument hd(16384);hd.set(d["heating"]);
      heating::RuntimeLayout layout;String names[MaxRooms];HeatConfig control;
      if(hd.overflowed()||!parseHeating(hd,layout,names)||!parseHeatConfig(hd,control,&why,&next)){
        error(400,why.isEmpty()?"Mapa/grupos KNX do aquecimento invalidos":why);return;
      }
      if(thermoPending){error(409,"Aguarda confirmacao do termostato");return;}
      pendingGeneralConfig.reset(new(std::nothrow) Config(next));
      if(!pendingGeneralConfig){error(503,"Memoria insuficiente para guardar");return;}
      pendingHeatingBody="";serializeJson(hd,pendingHeatingBody);
      pendingHeatingSave=true;pendingHeatingRestart=false;
      configSaveStartedAt=millis();configSavePhase=ConfigSavePhase::Stopping;
      configSaveMessage="A parar a bomba e os circuitos; aguarda feedback OFF para guardar todas as configurações…";
      pumpThermalGuard.cancelResume();heat.stop(configSaveStartedAt);
      for(unsigned i=0;i<4;++i)if(config.relay[i].enabled)setRelay(i,false);
      saveHeatingValues(true);
      StaticJsonDocument<256> response;response["pending"]=true;response["message"]=configSaveMessage;
      sendJson(response,202);return;
    }
    if(hc.enabled&&!next.thermostatMode){
      uint16_t groups[84];unsigned n=0;
      groups[n++]=hc.globalCommand;groups[n++]=hc.globalStatus;
      for(unsigned i=0;i<9;++i){groups[n++]=hc.command[i];groups[n++]=hc.feedback[i];}
      for(unsigned i=0;i<roomCount;++i){groups[n++]=hc.enable[i];groups[n++]=hc.status[i];groups[n++]=hc.temperature[i];groups[n++]=hc.setpoint[i];}
      for(unsigned i=0;i<n;++i){uint16_t g;
        for(const auto&r:next.relay)if(r.enabled&&((sensor::parseGroup(r.commandGroup.c_str(),g)&&g==groups[i])||(sensor::parseGroup(r.feedbackGroup.c_str(),g)&&g==groups[i]))){error(400,"Grupo reservado pelo aquecimento");return;}
        for(const auto&r:next.channel)if(r.enabled&&sensor::parseGroup(r.group.c_str(),g)&&g==groups[i]){error(400,"Grupo reservado pelo aquecimento");return;}
        for(const auto&in:next.input)if(in.enabled&&sensor::parseGroup(in.group.c_str(),g)&&g==groups[i]){error(400,"Grupo de input reservado pelo aquecimento");return;}
      }
    }
    if(!saveConfig(next)){
      error(500,"Falha ao guardar a configuracao na memoria");
      return;
    }
    const uint32_t now=millis();
    pumpThermalGuard.cancelResume();
    if(config.thermostatMode){
      thermoDemand=false;
      thermoPending=false;
      thermoFailed=false;
      thermoDirty=true;
      thermoSaveOffCommandSent=false;
      thermoSaveOffFeedbackSeen=false;
    }else{
      heat.stop(now);
    }
    for(unsigned i=0;i<4;++i)if(config.relay[i].enabled)setRelay(i,false);
    saveHeatingValues(true);
    if(next.thermostatMode&&heatingRequested){
      heatingRequested=heatingResumePending=false;
      if(!persistHeatingRequest(false))orbitSerial().println("Aquecimento: falha ao guardar estado OFF");
    }
    config=next;
    orbitSerial().println("AUDIT: configuracao guardada; reinicio");
    configSaveMessage="Configuração guardada; o ESP vai reiniciar e confirmar OFF no arranque.";
    configSavePhase=ConfigSavePhase::Saved;
    web.send(200,"application/json","{\"saved\":true,\"reboot\":true}");
    scheduleConfigRestart();
  });
  web.on("/api/thermostat",HTTP_POST,[]{
    if(!publicMutation())return;
    if(!config.thermostatMode||updating||restarting){error(409,"Termostato indisponivel");return;}
    StaticJsonDocument<256> d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))){error(400,"Pedido invalido");return;}
    if(d.containsKey("on")){
      if(!d["on"].is<bool>()){error(400,"Indica on verdadeiro ou falso");return;}
      if(powerState.paused&&d["on"].as<bool>()){error(409,"Liga primeiro o comando geral");return;}
      bool previous=config.thermostatOn;config.thermostatOn=d["on"];
      if(!saveConfig(config)){config.thermostatOn=previous;error(500,"Falha ao guardar");return;}
      thermoDirty=true;thermoFailed=false;
    } else if(d.containsKey("setpoint")) {
      if((!d["setpoint"].is<float>()&&!d["setpoint"].is<int>())||
         tunnel.state()!=knxip::State::Connected){error(409,"Setpoint ou KNX indisponivel");return;}
      float value=d["setpoint"];
      if(!std::isfinite(value)||value<5||value>30||std::fabs(value*2-std::round(value*2))>0.001f){error(400,"Setpoint: 5 a 30 °C, passos de 0,5");return;}
      uint16_t group;uint8_t bytes[2];
      if(!sensor::parseGroup(config.thermostatSetpointGroup.c_str(),group)||
         !sensor::encodeDpt9(value,bytes)||
         tunnel.write(group,bytes,2,false,ThermoSetpointToken)!=knxip::Result::Queued){error(503,"Fila KNX indisponivel");return;}
      float previous=config.thermostatSetpoint;config.thermostatSetpoint=value;
      if(!saveConfig(config)){config.thermostatSetpoint=previous;error(500,"KNX em fila mas falhou guardar a configuracao");return;}
      thermoSetpointDirty=false;
      thermoSetpointAt=millis();
    }else{error(400,"Indica on ou setpoint");return;}
    web.send(200,"application/json","{\"ok\":true}");
  });
  web.on("/api/knx/command",HTTP_POST,[]{
    if(!mutation())return;
    if(updating||restarting||tunnel.state()!=knxip::State::Connected){error(409,"KNX indisponivel");return;}
    StaticJsonDocument<256> d;
    if(web.arg("plain").length()>256||deserializeJson(d,web.arg("plain"))||
       !d["group"].is<const char*>()||!d["operation"].is<const char*>()){
      error(400,"Comando invalido");return;}
    uint16_t group;const String op=d["operation"].as<String>();
    if(!sensor::parseGroup(d["group"],group)){error(400,"Grupo KNX invalido");return;}
    if(powerBlocksGroup(group)&&op!="read"){error(409,"Saida bloqueada pelo comando geral");return;}
    knxip::Result result=knxip::Result::InvalidArgument;
    if(op=="read")result=tunnel.read(group);
    else if(op=="switch"&&d["value"].is<bool>())result=tunnel.writeBool(group,d["value"].as<bool>());
    else if(op=="float"&&(d["value"].is<float>()||d["value"].is<int>())){
      uint8_t bytes[2];if(sensor::encodeDpt9(d["value"].as<float>(),bytes))result=tunnel.write(group,bytes,2,false);
    }
    if(result!=knxip::Result::Queued){error(503,"Comando rejeitado ou fila KNX ocupada");return;}
    web.send(200,"application/json","{\"queued\":true}");
  });
  web.on("/api/backup",HTTP_GET,[]{
    if(!auth())return;
    DynamicJsonDocument d(32768),c(12288),h(16384);
    configJson(config,c,false);heatingJson(h);
    d["format"]="iot-sensor-backup-v1";d["config"].set(c.as<JsonObject>());
    d["heating"].set(h.as<JsonObject>());
    if(d.overflowed()){error(500,"Backup demasiado grande");return;}
    sendJson(d);
  });
  web.on("/api/backup",HTTP_POST,[]{
    if(!mutation())return;
    if(updating||restarting||!heatingSafe()){error(409,"Para o aquecimento antes de restaurar");return;}
    for(unsigned i=0;i<roomCount;++i)if(setpointPending[i]){error(409,"Aguarda a confirmacao KNX");return;}
    String body=web.arg("plain");
    if(body.length()>30000){error(413,"Backup demasiado grande");return;}
    DynamicJsonDocument d(32768),cd(12288),hd(16384);
    if(deserializeJson(d,body)||d["format"]!="iot-sensor-backup-v1"||
       !d["config"].is<JsonObject>()||!d["heating"].is<JsonObject>()){
      error(400,"Formato de backup invalido");return;}
    cd.set(d["config"].as<JsonObject>());cd.remove("wifiPassword");cd.remove("adminPassword");
    hd.set(d["heating"].as<JsonObject>());
    Config next;String why;
    if(!parseConfig(cd,config,next,why)){error(400,why);return;}
    if(!next.thermostatMode&&!thermostatSafe()){
      error(409,"Desliga o termostato e aguarda feedback OFF antes de restaurar");return;
    }
    heating::RuntimeLayout layout;String names[MaxRooms];HeatConfig heatNext;
    Config old=config;config=next;
    bool valid=parseHeating(hd,layout,names)&&parseHeatConfig(hd,heatNext);
    config=old;
    if(!valid){error(400,"Mapa KNX do backup invalido ou em conflito");return;}
    Preferences p;
    if(!p.begin("heating",false)){error(500,"NVS indisponivel");return;}
    String former=p.getString("layout","");String newLayout;serializeJson(hd,newLayout);
    bool saved=p.putString("layout",newLayout)==newLayout.length();p.end();
    if(!saved){error(500,"Falha ao guardar mapa");return;}
    if(!saveConfig(next)){
      if(p.begin("heating",false)){if(former.isEmpty())p.remove("layout");else p.putString("layout",former);p.end();}
      error(500,"Falha ao guardar configuracao");return;
    }
    web.send(200,"application/json","{\"restored\":true,\"reboot\":true}");
    scheduleRestart();
  });
  web.on("/api/relay", HTTP_POST, [] {
    if (!publicMutation()) return;
    if (updating || restarting) { error(409, "Dispositivo ocupado"); return; }
    if (web.arg("plain").length() > 128) { error(413, "Pedido demasiado grande"); return; }
    StaticJsonDocument<256> d;
    if (deserializeJson(d, web.arg("plain")) || !d["index"].is<int>() || !d["on"].is<bool>()) {
      error(400, "Indica index e on"); return;
    }
    int i = d["index"];
    if(powerState.paused&&d["on"].as<bool>()){error(409,"Liga primeiro o comando geral");return;}
    if (i < 0 || i >= 4 || !config.relay[i].enabled) { error(400, "Rele indisponivel"); return; }
    setRelay(unsigned(i), d["on"].as<bool>());
    web.send(200, "application/json", "{\"applied\":true}");
  });
  web.on("/api/status", HTTP_GET, [] {
    uint32_t now = millis();
    DynamicJsonDocument d(10240);
    d["name"] = config.name;
    d["build"] = __DATE__ " " __TIME__;
    d["firmware"] = FirmwareVersion;
    d["csrf"] = csrf;
    d["historyTime"] = time(nullptr)>=history::MinTime;
    d["ip"] =
        WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
    d["rssi"] = WiFi.RSSI();
    d["uptimeMs"] = now;
    d["freeHeap"] = ESP.getFreeHeap();
    orbitResources(d);
    d["powerEnabled"]=!powerState.paused;
    const bool stopped=powerOutputsOff();
    d["powerCanToggle"]=!updating&&!restarting&&configSavePhase!=ConfigSavePhase::Stopping&&configSavePhase!=ConfigSavePhase::Saved&&(!powerState.paused||stopped);
    const bool stopTimeout=powerState.paused&&!stopped&&sensor::elapsed(now,powerStoppedAt,90000);
    d["powerLevel"]=!powerStorageOk||stopTimeout?"critical":powerState.paused&&!stopped?"warning":"ok";
    d["powerLabel"]=!powerStorageOk?"Estado nao guardado":stopTimeout?"Sem confirmacao":powerState.paused&&!stopped?"A parar":"";
    d["knx"] = stateName();
    d["individual"] = individualText(tunnel.individualAddress());
    d["bme"] = bmeOk;
    d["oled"] = oledOk;
    d["showDiagnostics"] = config.showDiagnostics;
    d["thermostatMode"] = config.thermostatMode;
    JsonObject th = d.createNestedObject("thermostat");
    th["name"] = config.thermostatName;th["on"] = !powerState.paused&&config.thermostatOn;
    th["setpoint"] = config.thermostatSetpoint;th["margin"] = config.thermostatMargin;
    th["demand"] = thermoDemand;th["feedbackKnown"] = thermoFeedbackKnown;
    th["knxConnected"] = tunnel.state()==knxip::State::Connected;
    th["feedback"] = thermoReported;th["pending"] = thermoPending;
    th["failed"] = thermoFailed;th["temperatureValid"] = fresh(0,now);
    if(fresh(0,now))th["temperature"] = readings[0].value;
    else th["temperature"] = nullptr;
    d["i2cMain"] = bmeI2cScan;
    d["i2cOled"] = oledI2cScan;
    d["lastEvent"] = lastEvent;
    d["sent"] = tunnel.stats().sentAttempts;
    d["acked"] = tunnel.stats().acknowledged;
    d["failed"] = tunnel.stats().failed;
    JsonArray channels = d.createNestedArray("channels");
    for (unsigned i = 0; i < 5; ++i) {
      JsonObject o = channels.createNestedObject();
      o["name"] = config.channel[i].name;
      o["valid"] = fresh(i, now);
      float change;
      if(i<2&&fresh(i,now)&&ambientTrend[i].delta(now,readings[i].value,change))
        o["trend30m"]=change;
      if (fresh(i, now))
        o["value"] = readings[i].value;
      else
        o["value"] = nullptr;
      o["unit"] = i == 1 ? "%" : i == 2 ? "Pa" : "°C";
    }
    JsonArray outputs = d.createNestedArray("relays");
    for (unsigned i = 0; i < 4; ++i) {
      JsonObject o = outputs.createNestedObject();
      o["name"] = config.relay[i].name; o["enabled"] = config.relay[i].enabled;
      o["on"] = relays[i].on; o["gpio"] = config.relay[i].gpio;
      o["feedbackPending"] = relays[i].dirty || relays[i].pending || relays[i].readRequested;
    }
    JsonArray digitalInputs = d.createNestedArray("inputs");
    for(unsigned i=0;i<4;++i){auto item=digitalInputs.createNestedObject();
      item["name"]=config.input[i].name;item["enabled"]=config.input[i].enabled;
      item["active"]=inputs[i].active;item["gpio"]=config.input[i].gpio;}
    JsonArray roms = d.createNestedArray("roms");
    for (unsigned i = 0; i < romCount; ++i)
      roms.add(detectedRom[i]);
    JsonArray t = d.createNestedArray("telegrams");
    const bool details=authenticated();
    if(details)for (unsigned i = 0; i < logCount; ++i)
      t.add(logs[(logNext + MaxLogs - logCount + i) % MaxLogs]);
    if(!details){
      for(const char* key:{"individual","i2cMain","i2cOled","lastEvent","sent","acked","failed","freeHeap","bme","oled"})d.remove(key);
      roms.clear();d["showDiagnostics"]=false;
      for(JsonObject item:d["relays"].as<JsonArray>())item.remove("gpio");
      for(JsonObject item:d["inputs"].as<JsonArray>())item.remove("gpio");
    }
    sendJson(d);
  });
  web.on("/api/time",HTTP_GET,[]{if(!auth())return;StaticJsonDocument<512>d;orbitTime::status(d);d["storageAvailable"]=historyStorage;sendJson(d);});
  web.on("/api/time/sync",HTTP_POST,[]{
    if(!mutation())return;
    if(updating||!orbitTime::synchronize(config.timezone.c_str(),config.ntpServer.c_str(),config.ntpSecondary.c_str())){error(409,"Sem Wi-Fi ou sincronizacao/OTA em curso");return;}
    orbitSerial().println("AUDIT: sincronizacao NTP pedida");web.send(202,"application/json","{\"pending\":true}");
  });
  web.on("/api/update/status",HTTP_GET,[]{
    if(!auth())return;
    StaticJsonDocument<512>d;String reason=otaBlockReason();
    d["ready"]=reason.isEmpty();d["reason"]=reason;
    d["maxSize"]=ESP.getFreeSketchSpace();sendJson(d);
  });
  web.on("/api/update",HTTP_POST,[]{
    if(!mutation()){otaUpload.abort();updating=uploadAllowed=updateOk=false;return;}
    const bool ok=uploadAllowed&&updateOk&&otaUpload.finish();
    // Preserve the actual failure before abort() replaces it with "interrompida".
    String reason=otaRejectReason;
    if(!ok&&reason.isEmpty())reason=otaUpload.error();
    if(!ok&&reason.isEmpty())reason="Atualizacao nao iniciada";
    if(!ok&&uploadAllowed&&Update.hasError())reason+=" (SDK: "+String(Update.errorString())+")";
    const int status=otaRejectStatus;
    uploadAllowed=false;updating=false;updateOk=false;
    if(!ok){otaUpload.abort();orbitSerial().println("OTA recusada: "+reason);error(status,reason);return;}
    web.send(200,"application/json","{\"updated\":true}");scheduleRestart();
  },[]{
    HTTPUpload& u=web.upload();
    if(u.status==UPLOAD_FILE_START){
      if(updating){otaRejectReason="Envia apenas um ficheiro de firmware por atualizacao";otaRejectStatus=409;otaUpload.abort();updateOk=false;return;}
      uploadAllowed=updateOk=false;otaRejectReason="";otaRejectStatus=400;
      if(!authenticated()||web.header("X-CSRF-Token")!=csrf){otaRejectReason="Sessao invalida; volta a entrar nas Configuracoes";otaRejectStatus=403;return;}
      otaRejectReason=otaBlockReason();
      if(!otaRejectReason.isEmpty()){otaRejectStatus=409;return;}
      uploadAllowed=true;updating=true;lastUploadAt=millis();saveHeatingValues(true);tunnel.stop(millis());
      updateOk=otaUpload.start(size_t(web.header("X-Firmware-Size").toInt()));
    }else if(u.status==UPLOAD_FILE_WRITE&&uploadAllowed){lastUploadAt=millis();pollTunnel(lastUploadAt);if(updateOk)updateOk=otaUpload.write(u.buf,u.currentSize);}
    else if(u.status==UPLOAD_FILE_ABORTED){otaRejectReason="Upload interrompido; volta a selecionar o firmware.bin e tenta novamente";otaUpload.abort();updating=uploadAllowed=updateOk=false;}
  });
  web.onNotFound([] {
    error(404, "Nao encontrado");
  });
  web.begin();
}
void serialCommands() {
  while (orbitSerial().available()) {
    char c = char(orbitSerial().read());
    if (c == '\r')
      continue;
    if (c != '\n') {
      if (serialLine.length() < 100 && !serialOverflow)
        serialLine += c;
      else
        serialOverflow = true;
      continue;
    }
    String line = serialLine;
    serialLine = "";
    if (serialOverflow) {
      serialOverflow = false;
      orbitSerial().println("Comando demasiado longo");
      continue;
    }
    line.trim();
    if (line == "HELP") {
      orbitSerial().println("STATUS | SETUP | READ a/b/c | WRITE a/b/c 0|1 | FLOAT a/b/c valor | REBOOT");
    } else if (line == "STATUS") {
      orbitSerial().println("IP " + WiFi.localIP().toString() + " KNX " + stateName());
    } else if (line == "SETUP") {
      openAp();
      Serial.println(String("Password AP: ") + (apPassword()[0] ? apPassword() : "(rede aberta)"));
      Serial.println("Administrador: admin; password guardada nao divulgada");
      orbitSerial().println("Web: utilizador admin; login na pagina Configuracoes");
    } else if (line == "REBOOT") {
      scheduleRestart();
    } else {
      char cmd[8] = {}, group[16] = {}, extra = 0;
      float value = 0;
      int count = sscanf(line.c_str(), "%7s %15s %f %c", cmd, group, &value, &extra);
      uint16_t g;
      knxip::Result result = knxip::Result::InvalidArgument;
      if (!updating && !restarting && sensor::parseGroup(group, g)) {
        if (count == 2 && !strcmp(cmd, "READ"))
          result = tunnel.read(g);
        else if (count == 3 && !strcmp(cmd, "WRITE") && (value == 0 || value == 1)&&!powerBlocksGroup(g))
          result = tunnel.writeBool(g, value != 0);
        else if (count == 3 && !strcmp(cmd, "FLOAT")&&!powerBlocksGroup(g)) {
          uint8_t b[2];
          if (sensor::encodeDpt9(value, b))
            result = tunnel.write(g, b, 2, false);
        }
      }
      orbitSerial().println("Resultado: " + String(int(result)) +
                     " (0=fila, 1=desligado, 2=fila cheia, 3=invalido)");
    }
  }
}
} // namespace
void setup() {
  orbitSerial().begin(115200);
  bootAt = millis();
  bool configured = loadConfig(config);
  orbitSerial().println(configured ? "Configuracao persistida carregada" :
                              "Configuracao ausente ou invalida; usar valores iniciais");
  if (!configured) {
    config.adminPassword = "iot-device";
    if (!saveConfig(config)) {
      orbitSerial().println("ERRO: configuracao nao persistida");
    }
    Serial.println("Primeiro acesso: admin / iot-device");
  }
  // Private test defaults are only used until credentials have been saved in flash.
  // Never overwrite a user's saved Web settings on every boot.
#ifdef LOCAL_WIFI_SSID
  if (config.ssid.isEmpty()) config.ssid = LOCAL_WIFI_SSID;
#endif
#ifdef LOCAL_WIFI_PASSWORD
  if (config.wifiPassword.isEmpty()) config.wifiPassword = LOCAL_WIFI_PASSWORD;
#endif
  loadHistory();loadPumpHistory();
  orbitTime::begin(config.timezone.c_str(),config.ntpServer.c_str(),config.ntpSecondary.c_str());
  loadHeating();
  loadPowerState();
  if(hc.enabled&&!config.thermostatMode)loadHeatingRequest();
  loadHeatingValues();
  initRelays();
  initInputs();
  csrf = randomSecret();
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(config.name.c_str());
  WiFi.setAutoReconnect(true);
  if(!config.wifiDhcp){IPAddress ip,mask,gateway,dns;ip.fromString(config.wifiIp);mask.fromString(config.wifiMask);gateway.fromString(config.wifiGateway);dns.fromString(config.wifiDns);WiFi.config(ip,gateway,mask,dns);}
  if (config.ssid.isEmpty())
    openAp();
  else {
    WiFi.begin(config.ssid.c_str(), config.wifiPassword.c_str());
    lastWifiAttempt = millis();
  }
  initSensors();
  setupWeb();
  orbitSerial().printf("Sensor KNX %s. HELP para comandos; SETUP para acesso local.\n", FirmwareVersion);
}
void loop() {
  uint32_t now = millis();
  if (updating && sensor::elapsed(now, lastUploadAt, 60000)) {
    otaUpload.abort();
    updating = false;
    uploadAllowed = false;
    updateOk = false;
  }
  network(now);
  if(apActive)recoveryDns.processNextRequest();
  pollTunnel(now);
  web.handleClient();
  serialCommands();
  if (!updating && !restarting) {
    const uint32_t sampledAt=millis();
    sampleSensors(sampledAt);
    for(unsigned i=0;i<2;++i)ambientTrend[i].sample(sampledAt,readings[i].value,fresh(i,sampledAt));
    historyLoop(sampledAt);pumpHistoryLoop(sampledAt);
    inputLoop(millis());
    thermostatLoop(millis());
    heatingLoop(millis());
    publishRelays(millis());
    publish(millis());
    display(millis());
  }
  if(!updating&&!restarting)configSaveLoop(millis());
  pollTunnel(millis());
  if (restarting &&
      (tunnel.state() == knxip::State::Stopped || sensor::elapsed(millis(), restartAt, 11000)) &&
      sensor::elapsed(millis(), restartAt, 1500))
    ESP.restart();
  delay(1);
}
