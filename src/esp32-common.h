#include <Arduino.h>
#if !defined(NL_NO_DISPLAY)
#include "SSD1306Wire.h"
#endif
#include "WiFi.h"
#include "Preferences.h"
#include "StringStream.h"
#include "log_out.h"
#include "DNSServer.h"

#include <mdns.h>
#include <mdns_console.h>
// see https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/protocols/mdns.html


/*
lib_deps=
    ESP8266 and ESP32 OLED driver for SSD1306 displays,
    CmdParser@984806de91
    ESP Async WebServer@1.2.3
*/
// https://github.com/pvizeli/CmdParser
#include "CmdBuffer.hpp"
#include "CmdParser.hpp"
#include "CmdCallback.hpp"

#include "SPIFFS.h"
#include "esp_wifi.h"
#include "ESPAsyncWebServer.h"

// board at https://www.amazon.com/gp/product/B07DKD79Y9
const int oled_address=0x3c;
const int pin_oled_sda = 4;
const int pin_oled_sdl = 15;
const int pin_oled_rst = 16;

#if defined(NL_NO_DISPLAY)
// A board with no OLED (the ESP32-S3 Super Mini): the status lines go
// nowhere, and pins 4, 15 and 16 are left alone.
struct NoDisplay {
  void init() {}
  void clear() {}
  void drawString(int16_t, int16_t, const String &) {}
  void display() {}
};
NoDisplay display;
#else
SSD1306Wire display(oled_address, pin_oled_sda, pin_oled_sdl);
#endif
Preferences preferences;
String ap_ssid;

bool every_n_ms(unsigned long last_loop_ms, unsigned long loop_ms, unsigned long ms) {
  return (last_loop_ms % ms) + (loop_ms - last_loop_ms) >= ms;
}

class LineReader {
  public:
  const uint32_t buffer_size = 500;
  String buffer;
  String line;
  bool line_available = true;

  LineReader() {
    buffer.reserve(buffer_size);
    line.reserve(buffer_size);
  }

  bool get_line(Stream & stream) {
    while(stream.available()) {
      char c = (char)stream.read();
      if(c=='\n') continue;
      if(c== '\r') {
        if(true){ //buffer.length() > 0) {
          line = buffer;
          buffer = "";
          return true;
        }
      } else {
        buffer.concat(c);
      }
    }
    return false;
  }
};

class CommandEnvironment {
public:
  CommandEnvironment(CmdParser & args, Stream & cout, Stream & cerr) 
  : args(args),cout(cout),cerr(cerr)
  {
  }
  CmdParser & args;
  Stream & cout;
  Stream & cerr;
  bool ok = true;
};

typedef void (*CommandCallback)(CommandEnvironment &env);


class Command {
public:
  Command() 
    : execute(nullptr)
  {}
  Command(const char * name, CommandCallback callback, const char * helpstring = nullptr) {
    this->name = name;
    this->execute = callback;
    this->helpstring = helpstring;
  }
  String name;
  CommandCallback execute;
  String helpstring;
};

const int wifi_port = 80;
AsyncWebServer server(wifi_port);
DNSServer dns_server;

// Joins the strongest point with this network name. The core's default,
// WIFI_FAST_SCAN, joins the first one it hears, which on a mesh (Google Wifi)
// is often one across the house; sorting by signal only applies to a scan of
// every channel. Both settings are static in the core, so they also hold for
// its own reconnect after a drop.
void wifi_join_strongest(const String & ssid, const String & password) {
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.begin(ssid.c_str(), password.c_str());
}

class WifiTask {
public:
  unsigned long connect_start_ms = 0;
  unsigned long last_execute_ms = 0;
  String ssid;
  String password;

  bool enabled=false;
  bool trace = false;
  bool log_serial = true;

  // Reported in statistics: connections lost since boot, and the station's
  // last disconnect reason (wifi_err_reason_t, set by the event handler).
  uint32_t drops = 0;
  volatile uint8_t last_disconnect_reason = 0;

  // Moving to a stronger point while connected: a controller stays on the
  // point it joined, however weak, until the connection drops. When the
  // signal is weak it looks for a much stronger point with the same name.
  static const uint32_t roam_first_ms = 2 * 60 * 1000;   // after connecting
  static const uint32_t roam_every_ms = 10 * 60 * 1000;
  static const int roam_below_dbm = -67;
  static const int roam_margin_db = 8;
  uint32_t moves = 0;                    // reported in statistics
  static const uint32_t roam_scan_limit_ms = 15000;
  unsigned long connected_ms = 0;
  unsigned long last_roam_check_ms = 0;
  unsigned long roam_scan_start_ms = 0;
  bool roam_checked = false;             // since connecting
  bool roam_scanning = false;
  volatile bool moving = false;          // the move's own disconnect isn't a drop

  enum {
    status_disabled,
    status_not_connected,
    status_connecting,
    status_connected
  } current_state = status_disabled;

  void set_enable(bool enable_wifi) {
    if(enable_wifi==this->enabled) return;
    enabled = enable_wifi;
    if(enabled) {
      current_state = status_not_connected;
    } else {
      WiFi.disconnect(true, true);
      current_state = status_disabled;
    }
  }

  void start_mdns_service()
  {
    preferences.begin("main");
    String host_name = preferences.getString("bt_name", "default");
    preferences.end();

    

    //initialize mDNS service
    esp_err_t err = mdns_init();
    if (err) {
        log_out.printf("MDNS Init failed: %d\n", err);
        return;
    }
    log_out.println("MDNS started");

    //set hostname
    mdns_hostname_set(host_name.c_str());
    // mdns_service_add(host_name.c_str(), "_nerd_lights", "_tcp", 80);
    //set default instance
    String instance_name = "Nerd Lights - " + host_name;
    mdns_instance_name_set(host_name.c_str());
    log_out.println("MDNS instance set");
  }

// advertise servies over mdns
// note: test from command line with 
//       avahi-browse "_nerd_lights._tcp" -r

void add_mdns_services()
{
    //add our services
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    mdns_service_add(NULL, "_nerd_lights", "_tcp", 80, NULL, 0);

    //NOTE: services must be added before their properties can be set
    //use custom instance for the web server
    mdns_service_instance_name_set("_http", "_tcp", "Nerd Lights - Default");

    

    // mdns_txt_item_t serviceTxtData[3] = {
    //     {"board","{esp32}"},
    //     {"u","user"},
    //     {"p","password"}
    // };
    // //set txt data for service (will free and replace current data)
    // mdns_service_txt_set("_http", "_tcp", serviceTxtData, 3);

    // //change service port
    // mdns_service_port_set("_myservice", "_udp", 4321);
}


  void set_connection_info(String ssid, String password) {
    WiFi.disconnect();
    WiFi.setHostname("hostname1");
    this->ssid = ssid;
    this->password = password;
    if(current_state != status_disabled) {
      current_state = status_not_connected;
    }

    log_out.print("connection info set to ssid: ");
    log_out.print(ssid);
    // Never print the password: serial output reaches anyone with a cable.
    log_out.print(password.length() ? " (password set)" : " (no password)");
    log_out.println();
  }


  // While connected: every roam_every_ms, if the signal is weaker than
  // roam_below_dbm, scan (in the background, about 2 s off channel; patterns
  // keep running) for this network's name, and move to a point at least
  // roam_margin_db stronger.
  void roam(unsigned long ms) {
    if(!roam_scanning) {
      if(ms - connected_ms < roam_first_ms) return;
      if(roam_checked && ms - last_roam_check_ms < roam_every_ms) return;
      roam_checked = true;
      last_roam_check_ms = ms;
      if(WiFi.RSSI() >= roam_below_dbm) return;
      if(WiFi.scanNetworks(true, false, false, 120, 0, ssid.c_str()) == WIFI_SCAN_FAILED) {
        log_out.println("wifi check: couldn't start a scan");
        return;
      }
      roam_scan_start_ms = ms;
      roam_scanning = true;
      return;
    }
    int16_t n = WiFi.scanComplete();
    if(n == WIFI_SCAN_RUNNING) return;
    // The core reports a failure after 20x the per-channel time (2.4 s here),
    // but a scan while connected keeps returning to its own channel and
    // takes several seconds; its results still arrive. Wait for them.
    if(n == WIFI_SCAN_FAILED && ms - roam_scan_start_ms < roam_scan_limit_ms) return;
    roam_scanning = false;
    if(n < 0) {
      log_out.println("wifi check: the scan didn't finish");
      return;
    }

    String current = WiFi.BSSIDstr();
    int current_rssi = WiFi.RSSI();
    int best = -1;
    for(int i = 0; i < n; ++i) {
      if(WiFi.SSID(i) != ssid || WiFi.BSSIDstr(i) == current) continue;
      if(best < 0 || WiFi.RSSI(i) > WiFi.RSSI(best)) best = i;
    }
    log_out.printf("wifi check: %d dBm on %s; %d points with this name in %lu ms; strongest other %s (%d dBm)\n",
      current_rssi, current.c_str(), (int)n, ms - roam_scan_start_ms,
      best >= 0 ? WiFi.BSSIDstr(best).c_str() : "none", best >= 0 ? (int)WiFi.RSSI(best) : 0);
    if(best >= 0 && WiFi.RSSI(best) >= current_rssi + roam_margin_db) {
      uint8_t bssid[6];
      memcpy(bssid, WiFi.BSSID(best), sizeof(bssid));
      int32_t channel = WiFi.channel(best);
      log_out.printf("wifi moving from %s (%d dBm) to %s (%d dBm) channel %d\n",
        current.c_str(), current_rssi, WiFi.BSSIDstr(best).c_str(), (int)WiFi.RSSI(best), (int)channel);
      WiFi.scanDelete();
      ++moves;
      moving = true;
      connect_start_ms = ms;
      current_state = status_connecting;
      WiFi.begin(ssid.c_str(), password.c_str(), channel, bssid);
      return;
    }
    WiFi.scanDelete();
  }

  void execute() {
    auto ms = millis();
    auto wifi_status = WiFi.status();

    switch (current_state) {
      case status_disabled:
        break;

      case status_not_connected:
      {
        static bool ap_started = false;
        connect_start_ms = ms;
        WiFi.mode(WIFI_AP_STA);
        // WiFi.mode(WIFI_STA);
        esp_wifi_set_ps (WIFI_PS_NONE);
        if(!ap_started) {
          String mac = WiFi.macAddress();
          mac.replace(":","");
          ap_ssid = "nerdlights-"+mac.substring(6);
          ap_ssid.toLowerCase();
          const byte DNS_PORT = 53;
          IPAddress apIP(8,8,4,4); // The default android DNS       
          WiFi.softAP(ap_ssid.c_str());
          WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
          // if DNSServer is started with "*" for domain name, it will reply with
          // provided IP to all DNS request
          dns_server.start(DNS_PORT, "*", apIP);
          ap_started = true;
        }

        if(ssid.length()) {
          wifi_join_strongest(ssid, password);
        }
        current_state = status_connecting;
        server.begin();
      }
        break;
      
      case status_connecting:
        if(wifi_status == WL_CONNECT_FAILED) {
          moving = false;
          current_state = status_not_connected;
          if(trace) log_out.println("connection failed");
          current_state = status_not_connected;
          break;
        }
        if (wifi_status == WL_CONNECTED) {
          WiFi.softAPdisconnect(true);
#if defined(NL_WIFI_MODEM_SLEEP)
          // With the setup access point gone, the radio can sleep between
          // the router's beacons: much less heat, replies up to a beacon
          // interval later. Firmware downloads still keep it awake
          // (WiFi.setSleep(false) in the upgrade).
          esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
#endif
          configTime(-8*60*60, 1*60*60, "pool.ntp.org");
          tcpip_adapter_set_hostname(TCPIP_ADAPTER_IF_STA, "nerdlights");
          start_mdns_service();
          add_mdns_services();
          current_state = status_connected;
          connected_ms = ms;
          roam_checked = false;
          moving = false;
          log_out.printf("wifi connected to %s channel %d, %d dBm, in %lu ms\n",
            WiFi.BSSIDstr().c_str(), (int)WiFi.channel(), (int)WiFi.RSSI(), ms - connect_start_ms);
        } else {
          // An all-channel scan comes first (wifi_join_strongest).
          if(ms - connect_start_ms > 15000) {
            if(trace) log_out.print("couldn't connect, trying again");
            //WiFi.disconnect();
            // A failed move: join by name again, which also drops the BSSID.
            moving = false;
            current_state = status_not_connected;
            break;
          }
        }
        break;

      case status_connected:
        if (wifi_status != WL_CONNECTED) {
          ++drops;
          log_out.printf("wifi disconnected, reason %u\n", (unsigned)last_disconnect_reason);
          if(roam_scanning) {
            WiFi.scanDelete();
            roam_scanning = false;
          }
          current_state = status_not_connected;
          //server.end();
          //WiFi.disconnect();
          break;
        }
        roam(ms);
        break;

      default:
        log_out.println("invalid sate in WifiTask");
    }
    last_execute_ms = ms;
  }
};

WifiTask wifi_task;

void cmd_set_wifi_config(CommandEnvironment & env) {
  String ssid;
  String password;
  if(env.args.getParamCount() >= 1) {
    ssid = env.args.getCmdParam(1);
  }
  if(env.args.getParamCount() >= 2) {
    password = env.args.getCmdParam(2);
  }
  preferences.begin("main",false);
  preferences.putString("ssid", ssid.c_str());
  preferences.putString("password", password.c_str());
  preferences.end();
  wifi_task.set_connection_info(ssid, password);
  preferences.begin("main",true);
  env.cout.print("ssid set to \"");
  env.cout.print(preferences.getString("ssid"));
  // Report only that a password was stored. This reply also goes out over
  // MQTT (commands/result), and the broker allows anonymous subscribers.
  env.cout.print("\", password set (");
  env.cout.print(preferences.getString("password").length());
  env.cout.print(" characters)");
  env.cout.println();
  preferences.end();
}


std::vector<Command> commands;

void cmd_help(CommandEnvironment & env) {
  for(auto command : commands) {
    env.cout.print(command.name);
    env.cout.print(": ");
    env.cout.print(command.helpstring);
    env.cout.println();
  }
}
Command * get_command_by_name(const char * command_name) {
  for(auto & command : commands) {
    if(command.name == command_name) {
      return &command;
    }
  }
  return nullptr;
}

void init_display() {
#if defined(NL_NO_DISPLAY)
  return;
#endif
  // prepare oled display
  pinMode(pin_oled_rst, OUTPUT);
  digitalWrite(pin_oled_rst, LOW);
  delay(10);
  digitalWrite(pin_oled_rst, HIGH);
  delay(100);
  display.init();
}

void esp32_common_setup() {
  //Serial.begin(921600);
  if(!SPIFFS.begin()){
    log_out.println("SPIFFS.begin Failed");
    return;
  }
  log_out.println("SPIFFS started");
  preferences.begin("main", true);
  wifi_task.set_connection_info(preferences.getString("ssid",""), preferences.getString("password",""));
  wifi_task.set_enable(preferences.getBool("enable_wifi", true));
  preferences.end();

  init_display();


  // Runs on the WiFi task: only record the reason here, print nothing.
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if(!wifi_task.moving) wifi_task.last_disconnect_reason = info.wifi_sta_disconnected.reason;
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  commands.reserve(60);
  commands.emplace_back(Command{"help", cmd_help, "displays list of available commands"});
  commands.emplace_back(Command{"set_wifi_config", cmd_set_wifi_config, "{ssid} {password}"});
//  commands.emplace_back(Command{"set_enable_wifi", cmd_set_enable_wifi});

   server.on(
    "/command",
    HTTP_POST,
    // request
    [](AsyncWebServerRequest * request){
      //log_out.println("got a request");
      //log_out.println(request->contentLength());

      auto params=request->params();
      for(int i=0;i<params;i++){
        AsyncWebParameter* p = request->getParam(i);
        if(p->isPost() && p->name() == "body") {
          CmdParser parser;
          parser.setOptIgnoreQuote();
          String body = p->value();

          parser.parseCmd((char *)body.c_str());
          auto command = get_command_by_name(parser.getCommand());
          if(command == nullptr) {
              request->send(200,"text/plain","command failed");
          } else {
              String output_string;
              output_string.clear();
              output_string.reserve(500*30);
              StringStream output_stream(output_string);
              CommandEnvironment env(parser, output_stream, output_stream);
              command->execute(env);
              if(env.ok) {
                request->send(200,"text/plain", output_string);
                return;
              } else {
                request->send(200,"text/plain","command failed");
                return;
              }
          }
        }
        request->send(400,"text/plain","no post body sent");
      }
    }
    );
  

}

void esp32_common_loop() {
  static uint32_t last_loop_ms = 0;
  uint32_t loop_ms = millis();

  dns_server.processNextRequest();

  if(every_n_ms(loop_ms, last_loop_ms, 100)) {
    wifi_task.execute();
  }
  static LineReader line_reader;
  static String last_bluetooth_line;
  auto & serial = log_out;

  // check for a new line in bluetooth
  if(line_reader.get_line(serial)) {
    CmdParser parser;
    parser.parseCmd((char *)line_reader.line.c_str());
    Command * command = get_command_by_name(parser.getCommand());
    if(command) {
      CommandEnvironment env(parser, serial, serial);
      command->execute(env);
    } else {
      serial.print("ERROR: Command not found - ");
      serial.println(parser.getCommand());
    }
    last_bluetooth_line = line_reader.line;
  }

  last_loop_ms = loop_ms;
}
