#ifndef TYPES_H
#define TYPES_H

#include <Arduino.h>

#define MAX_STRIPS  8
#define MAX_OUTLETS 8
#define MAX_OUTLET_NAME 32

enum class StripState : uint8_t { Off, On, Mixed, Unknown };

struct OutletStatus {
  String name;
  bool state = false;
};

// Adding a field? Also copy it in publishStrip() (MasterBridge.ino).
struct PowerStrip {
  String name;  // name and ip are fixed after setup()
  String ip;
  String workingEndpoint;        // amps endpoint that returned a number
  StripState state = StripState::Unknown;
  float amps = 0;
  bool ampsValid = false;        // amps is a real sensor reading
  bool online = false;
  bool everPolled = false;       // at least one poll has completed
  uint8_t failCount = 0;         // consecutive failed polls
  uint8_t outletCount = 0;
  uint32_t nextAmpsProbeMs = 0;  // when to retry finding a sensor endpoint
  bool ampsProbeLogged = false;  // probe failure logged since coming online
  String lastError;              // why the last poll failed (empty when OK)
  String ampsDebug;              // endpoint + raw payload behind the reading
  OutletStatus outlets[MAX_OUTLETS];
};

enum class SystemState : uint8_t { Off, On, Mixed, Error, Sequencing, Updating };

// Declared here rather than in MasterBridge.ino: the Arduino build generates
// function prototypes at the top of the .ino, before any type defined there.
enum class CmdType : uint8_t { SequenceAll, SingleRack, RenameOutlet };
enum class CmdSource : uint8_t { Web, Button };
struct Command {
  CmdType type;
  CmdSource source;
  uint8_t rackIndex;
  uint8_t outlet;
  bool turnOn;
  char name[MAX_OUTLET_NAME + 1];
};

struct DebouncedButton {
  uint8_t pin = 0;
  bool stable = false;    // debounced state: true = pressed
  bool lastRaw = false;
  uint32_t lastChange = 0;
};

#endif
