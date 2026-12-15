"""Exercise the firmware's actual safe-save loop with fake NVS and OFF feedback."""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
source = (root / "src/main.cpp").read_text(encoding="utf-8")
loop = source[source.index("struct SettingsStore {"):source.index("bool parseHeatConfig(")]
harness = r'''#include "SettingsCommit.h"
#include <cassert>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
struct String : std::string {
  using std::string::string;
  using std::string::operator=;
  bool isEmpty() const { return empty(); }
};
struct Config { bool thermostatMode=false; int marker=1; };
Config config, persistedGeneral;
bool readable=true, keyExists=true, hardwareOff=false, generalOk=true;
unsigned writes=0, failedWrite=0, generalWrites=0, restarts=0;
String storedMap="old-map";
struct Preferences {
  bool begin(const char*,bool) { return readable; }
  void end() {}
  bool isKey(const char*) { return keyExists; }
  String getString(const char*,const char*) { return storedMap; }
  size_t putString(const char*,const String &value) {
    ++writes;keyExists=true;storedMap=value;
    if(writes==failedWrite){storedMap="partial";return 0;}
    return value.size();
  }
  bool remove(const char*) { keyExists=false;storedMap="";return true; }
};
bool saveConfig(const Config &next) {
  ++generalWrites;if(generalOk)persistedGeneral=next;return generalOk;
}
enum class ConfigSavePhase : uint8_t { Idle, Stopping, Saved, Failed };
ConfigSavePhase configSavePhase=ConfigSavePhase::Idle;
bool pendingHeatingSave=false, pendingHeatingRestart=false, restarting=false;
String pendingHeatingBody, configSaveMessage;
std::unique_ptr<Config> pendingGeneralConfig;
uint32_t configRestartAt=0, configSaveStartedAt=0;
constexpr uint32_t ConfigShutdownTimeoutMs=90000;
bool heatingSafe() { return hardwareOff; }
bool thermostatSafe() { return hardwareOff; }
namespace knxip { enum class State { Connected, Disconnected }; }
struct Tunnel { knxip::State state() { return knxip::State::Connected; } } tunnel;
namespace sensor { bool elapsed(uint32_t now,uint32_t at,uint32_t delay) { return uint32_t(now-at)>=delay; } }
struct Log { void println(const char*) {} void println(const String&) {} } logOutput;
Log &orbitSerial() { return logOutput; }
void scheduleRestart() { ++restarts;restarting=true; }
'''
tests = r'''
void stage(bool combined=true) {
  readable=keyExists=generalOk=true;hardwareOff=false;
  writes=failedWrite=generalWrites=restarts=0;storedMap="old-map";
  config=Config();persistedGeneral=config;restarting=false;
  pendingHeatingSave=true;pendingHeatingRestart=false;pendingHeatingBody="new-map";
  configSavePhase=ConfigSavePhase::Stopping;configSaveStartedAt=100;configRestartAt=0;
  pendingGeneralConfig.reset(combined?new Config():nullptr);
  if(combined)pendingGeneralConfig->marker=2;
}
int main() {
  stage();configSaveLoop(101);
  assert(writes==0&&generalWrites==0&&restarts==0);
  configSaveLoop(90100);
  assert(configSavePhase==ConfigSavePhase::Failed&&writes==0&&generalWrites==0&&restarts==0);
  assert(!pendingGeneralConfig&&!pendingHeatingSave&&storedMap=="old-map");
  stage();hardwareOff=true;configSaveLoop(101);
  assert(configSavePhase==ConfigSavePhase::Saved&&storedMap=="new-map");
  assert(config.marker==2&&persistedGeneral.marker==2&&generalWrites==1&&restarts==0);
  configSaveLoop(2600);assert(restarts==0);
  configSaveLoop(2601);assert(restarts==1);
  stage(false);hardwareOff=true;configSaveLoop(101);
  assert(configSavePhase==ConfigSavePhase::Saved&&generalWrites==0&&config.marker==1);
  stage();hardwareOff=true;failedWrite=1;configSaveLoop(101);
  assert(configSavePhase==ConfigSavePhase::Failed&&storedMap=="old-map"&&generalWrites==0);
  configSaveLoop(10000);assert(restarts==0);
  stage();hardwareOff=true;generalOk=false;configSaveLoop(101);
  assert(configSavePhase==ConfigSavePhase::Failed&&storedMap=="old-map"&&config.marker==1);
  assert(persistedGeneral.marker==1&&restarts==0&&!pendingGeneralConfig);
  stage();hardwareOff=true;readable=false;configSaveLoop(101);
  assert(configSavePhase==ConfigSavePhase::Failed&&writes==0&&generalWrites==0&&restarts==0);
  std::cout << "PASS firmware safe-save loop: OFF wait/timeout, combined save, map-only, storage failures, rollback and delayed reboot\n";
}
'''
build = root / "build"
build.mkdir(exist_ok=True)
cpp = build / "settings_save_integration.cpp"
cpp.write_text(harness + loop + tests, encoding="utf-8")
exe = build / ("settings_save_integration.exe" if sys.platform == "win32" else "settings_save_integration")
subprocess.run([sys.argv[1], "-std=c++14", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(root / "include"), str(cpp), "-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
