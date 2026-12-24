#include "console.h"
#include "config.h"
#include "clipsync.h"

namespace {

enum class Mode { Command, WifiSsid, WifiPassword };

Mode mode = Mode::Command;
String line;
String pendingSsid;

void prompt() {
  switch (mode) {
  case Mode::Command:
    Serial.print("> ");
    break;
  case Mode::WifiSsid:
    Serial.print("Network name (SSID): ");
    break;
  case Mode::WifiPassword:
    Serial.print("Password (blank for an open network): ");
    break;
  }
}

void help() {
  Serial.println("Commands:");
  Serial.println("  status              Wi-Fi, sync, and playback state");
  Serial.println("  wifi                add a Wi-Fi network (asks for name and password)");
  Serial.println("  wifi list           list saved networks");
  Serial.println("  wifi forget <name>  remove a saved network");
  Serial.println("  set <key> <value>   change a setting, e.g. set brightness 120");
  Serial.println("                      keys: brightness, default_fps, shuffle, loops_per_clip,");
  Serial.println("                      sync.manifest_url, sync.interval_minutes, sync.max_storage_gb");
  Serial.println("  config              print config.json (passwords hidden)");
  Serial.println("  sync                sync with the manifest now");
  Serial.println("  remount             unmount the SD card and mount it again");
  Serial.println("  reboot              restart the ornament");
}

void saved(bool ok, const String &error) {
  if (ok) {
    Serial.println("saved");
    console::onConfigChanged();
  } else {
    Serial.printf("not saved: %s\n", error.c_str());
  }
}

void addWifi(const String &ssid, const String &password) {
  String error;
  bool ok = config::update(
      [&](JsonDocument &doc) {
        JsonArray list = doc["wifi"].is<JsonArray>() ? doc["wifi"].as<JsonArray>()
                                                      : doc["wifi"].to<JsonArray>();
        for (JsonObject network : list) {
          if (ssid == (network["ssid"] | "")) {
            network["password"] = password; // same network again: update the password
            return;
          }
        }
        JsonObject network = list.add<JsonObject>();
        network["ssid"] = ssid;
        network["password"] = password;
      },
      error);
  saved(ok, error);
  if (ok) {
    clipsync::requestNow();
  }
}

void forgetWifi(const String &ssid) {
  String error;
  bool found = false;
  bool ok = config::update(
      [&](JsonDocument &doc) {
        JsonArray list = doc["wifi"].as<JsonArray>();
        for (size_t i = 0; i < list.size(); i++) {
          if (ssid == (list[i]["ssid"] | "")) {
            list.remove(i);
            found = true;
            return;
          }
        }
      },
      error);
  if (ok && !found) {
    Serial.println("no saved network with that name");
    return;
  }
  saved(ok, error);
}

void listWifi() {
  Config settings;
  String error;
  config::load(settings, error);
  if (settings.wifi.empty()) {
    Serial.println("no saved networks");
  }
  for (const WifiNetwork &network : settings.wifi) {
    Serial.printf("  %s\n", network.ssid.c_str());
  }
}

// `set a.b value`: the value is stored as JSON when it parses as a number or boolean, and as
// a string otherwise.
void setValue(const String &key, const String &value) {
  static const char *const allowed[] = {"brightness", "default_fps", "shuffle", "loops_per_clip",
                                        "sync.manifest_url", "sync.interval_minutes",
                                        "sync.max_storage_gb"};
  bool known = false;
  for (const char *name : allowed) {
    known = known || key == name;
  }
  if (!known) {
    Serial.println("unknown key; type help for the list");
    return;
  }
  String error;
  bool ok = config::update(
      [&](JsonDocument &doc) {
        JsonDocument parsed;
        bool scalar = !deserializeJson(parsed, value) &&
                      (parsed.is<float>() || parsed.is<bool>());
        // Assigning through the document's own accessor creates the member if it is missing.
        auto assign = [&](auto member) {
          if (scalar) {
            member.set(parsed.as<JsonVariantConst>());
          } else {
            member.set(value);
          }
        };
        int dot = key.indexOf('.');
        if (dot < 0) {
          assign(doc[key]);
        } else {
          String section = key.substring(0, dot);
          if (!doc[section].is<JsonObject>()) {
            doc[section].to<JsonObject>();
          }
          assign(doc[section][key.substring(dot + 1)]);
        }
      },
      error);
  saved(ok, error);
}

void printStatus() {
  clipsync::Status s = clipsync::status();
  console::printAppStatus();
  Serial.printf("wifi: %s", s.wifiConnected ? "connected" : "not connected");
  if (s.wifiConnected) {
    Serial.printf(" to %s, ip %s", s.ssid.c_str(), s.ip.c_str());
  }
  Serial.println();
  Serial.printf("sync: %s\n", s.configured ? "configured" : "not configured");
  if (s.lastResult.length()) {
    Serial.printf("  last result: %s\n", s.lastResult.c_str());
  }
  if (s.lastOkMs) {
    Serial.printf("  last success: %lu min ago\n", (unsigned long)((millis() - s.lastOkMs) / 60000));
  }
  Serial.printf("  since boot: %u downloaded, %u deleted\n", (unsigned)s.downloaded,
                (unsigned)s.deleted);
}

void runCommand(String text) {
  text.trim();
  if (text.length() == 0) {
    return;
  }
  int space = text.indexOf(' ');
  String verb = space < 0 ? text : text.substring(0, space);
  String rest = space < 0 ? "" : text.substring(space + 1);
  rest.trim();

  if (verb == "help" || verb == "?") {
    help();
  } else if (verb == "status") {
    printStatus();
  } else if (verb == "wifi" && rest.length() == 0) {
    mode = Mode::WifiSsid;
  } else if (verb == "wifi" && rest == "list") {
    listWifi();
  } else if (verb == "wifi" && rest.startsWith("forget ")) {
    String ssid = rest.substring(7);
    ssid.trim();
    forgetWifi(ssid);
  } else if (verb == "set") {
    int split = rest.indexOf(' ');
    if (split < 0) {
      Serial.println("usage: set <key> <value>");
    } else {
      String value = rest.substring(split + 1);
      value.trim();
      setValue(rest.substring(0, split), value);
    }
  } else if (verb == "config") {
    Serial.println(config::describe());
  } else if (verb == "sync") {
    Serial.println("sync requested");
    clipsync::requestNow();
  } else if (verb == "remount") {
    console::remountCard();
  } else if (verb == "reboot") {
    Serial.println("rebooting");
    Serial.flush();
    ESP.restart();
  } else {
    Serial.println("unknown command; type help");
  }
}

void finishLine() {
  Serial.println();
  String text = line;
  line = "";
  switch (mode) {
  case Mode::Command:
    runCommand(text);
    break;
  case Mode::WifiSsid:
    text.trim();
    if (text.length() == 0) {
      Serial.println("cancelled");
      mode = Mode::Command;
    } else {
      pendingSsid = text;
      mode = Mode::WifiPassword;
    }
    break;
  case Mode::WifiPassword:
    mode = Mode::Command;
    addWifi(pendingSsid, text); // not trimmed: passwords may end in a space
    pendingSsid = "";
    break;
  }
  prompt();
}

} // namespace

namespace console {

void poll() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n') {
      // Treat CR, LF, and CRLF as one line ending.
      if (c == '\n' && line.length() == 0 && mode == Mode::Command) {
        continue;
      }
      finishLine();
    } else if (c == 0x08 || c == 0x7F) {
      if (line.length() > 0) {
        line.remove(line.length() - 1);
        Serial.print("\b \b");
      }
    } else if (c >= 0x20 && line.length() < 200) {
      line += c;
      // Echo, since serial monitors don't. Passwords echo as stars.
      Serial.print(mode == Mode::WifiPassword ? '*' : c);
    }
  }
}

} // namespace console
