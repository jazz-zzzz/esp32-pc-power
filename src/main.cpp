#include <Arduino.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiUdp.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

namespace {

constexpr uint8_t kPwrSwPin = 4; // Safe non-strapping GPIO4 for PC817 optocoupler
constexpr uint32_t kPulseShortMs = 350;
constexpr uint32_t kPulseForceOffMs = 5500;
constexpr uint32_t kWifiConnectTimeoutMs = 20000;
constexpr uint32_t kReconnectIntervalMs = 5000;
constexpr char kBemfaHost[] = "bemfa.com";
constexpr uint16_t kBemfaPort = 9501;
constexpr char kSetupApSsid[] = "ESP32-PC-Power";

struct AppConfig {
    String ssid;
    String pass;
    String uid;
    String topic;
    String macEth;
    String macWifi;
    bool hwEnabled = false;
};

AppConfig gConfig;
Preferences gPrefs;
WiFiClient gNetClient;
PubSubClient gMqtt(gNetClient);
WiFiUDP gUdp;
WebServer gWeb(80);
DNSServer gDns;

bool gApMode = false;
bool gDnsRunning = false;
uint32_t gLastReconnectMs = 0;
String gLastAction = "Ready";

// Non-blocking hardware pulse state so WebServer/MQTT keep servicing during forceoff.
bool gPulseActive = false;
uint32_t gPulseEndMs = 0;

void startHardwarePulse(uint32_t durationMs) {
    if (!gConfig.hwEnabled) {
        Serial.println("[HW] Optocoupler disabled, ignoring pulse.");
        return;
    }
    digitalWrite(kPwrSwPin, HIGH);
    gPulseActive = true;
    gPulseEndMs = millis() + durationMs;
    Serial.printf("[HW] GPIO%u HIGH for %lu ms\n", kPwrSwPin, static_cast<unsigned long>(durationMs));
}

void updateHardwarePulse() {
    if (gPulseActive && static_cast<int32_t>(millis() - gPulseEndMs) >= 0) {
        digitalWrite(kPwrSwPin, LOW);
        gPulseActive = false;
        Serial.printf("[HW] GPIO%u LOW (pulse finished)\n", kPwrSwPin);
    }
}

bool parseMac(const String &macStr, uint8_t out[6]) {
    unsigned int bytes[6] = {0};
    String clean = macStr;
    clean.trim();
    if (clean.length() != 17) return false;

    int parsed = sscanf(clean.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x",
                        &bytes[0], &bytes[1], &bytes[2],
                        &bytes[3], &bytes[4], &bytes[5]);
    if (parsed != 6) {
        parsed = sscanf(clean.c_str(), "%2x-%2x-%2x-%2x-%2x-%2x",
                        &bytes[0], &bytes[1], &bytes[2],
                        &bytes[3], &bytes[4], &bytes[5]);
    }
    if (parsed != 6) return false;
    for (int i = 0; i < 6; ++i) {
        out[i] = static_cast<uint8_t>(bytes[i]);
    }
    return true;
}

bool sendWolMac(const String &macStr) {
    uint8_t mac[6];
    if (!parseMac(macStr, mac)) return false;

    uint8_t packet[102];
    memset(packet, 0xFF, 6);
    for (int i = 1; i <= 16; ++i) {
        memcpy(packet + i * 6, mac, 6);
    }

    IPAddress globalBcast(255, 255, 255, 255);
    IPAddress subnetBcast(static_cast<uint32_t>(WiFi.localIP()) |
                          ~static_cast<uint32_t>(WiFi.subnetMask()));

    for (int burst = 0; burst < 3; ++burst) {
        gUdp.beginPacket(globalBcast, 9);
        gUdp.write(packet, sizeof(packet));
        gUdp.endPacket();

        gUdp.beginPacket(subnetBcast, 9);
        gUdp.write(packet, sizeof(packet));
        gUdp.endPacket();
        delay(20);
    }
    Serial.printf("[WOL] Sent 3x magic packet to %s (via %s)\n",
                  macStr.c_str(), subnetBcast.toString().c_str());
    return true;
}

void triggerWake() {
    bool sentAny = false;
    if (gConfig.macEth.length() > 0) sentAny |= sendWolMac(gConfig.macEth);
    if (gConfig.macWifi.length() > 0) sentAny |= sendWolMac(gConfig.macWifi);
    if (gConfig.hwEnabled) startHardwarePulse(kPulseShortMs);
    gLastAction = sentAny ? "WoL sent" : "WoL skipped (no valid MAC)";
    if (gConfig.hwEnabled) gLastAction += " + HW pulse";
}

void publishFeedback(const char *msg) {
    if (gMqtt.connected() && gConfig.topic.length() > 0) {
        String feedbackTopic = gConfig.topic + "/up";
        gMqtt.publish(feedbackTopic.c_str(), msg);
    }
}

void handleCommand(String payload) {
    payload.trim();
    payload.toLowerCase();
    Serial.printf("[CMD] Payload: '%s'\n", payload.c_str());

    if (payload == "on" || payload == "wol") {
        triggerWake();
        publishFeedback("on");
    } else if (payload == "off") {
        if (gConfig.hwEnabled) {
            startHardwarePulse(kPulseShortMs);
            gLastAction = "HW short pulse (off)";
            publishFeedback("off");
        } else {
            gLastAction = "Ignored 'off' (HW pin disabled)";
            Serial.println("[CMD] Ignored 'off' because hardware optocoupler is disabled.");
        }
    } else if (payload == "pulse") {
        if (gConfig.hwEnabled) {
            startHardwarePulse(kPulseShortMs);
            gLastAction = "HW short pulse";
            publishFeedback("pulse");
        } else {
            gLastAction = "Ignored 'pulse' (HW pin disabled)";
        }
    } else if (payload == "forceoff") {
        if (gConfig.hwEnabled) {
            startHardwarePulse(kPulseForceOffMs);
            gLastAction = "HW 5.5s force-off";
            publishFeedback("forceoff");
        } else {
            gLastAction = "Ignored 'forceoff' (HW pin disabled)";
        }
    }
}

void mqttCallback(char *topic, byte *payload, unsigned int length) {
    (void)topic;
    String msg;
    msg.reserve(length);
    for (unsigned int i = 0; i < length; ++i) {
        msg += static_cast<char>(payload[i]);
    }
    handleCommand(msg);
}

void loadConfig() {
    gPrefs.begin("pcpower", true);
    gConfig.ssid = gPrefs.getString("ssid", DEFAULT_WIFI_SSID);
    gConfig.pass = gPrefs.getString("pass", DEFAULT_WIFI_PASS);
    gConfig.uid = gPrefs.getString("uid", DEFAULT_BEMFA_UID);
    gConfig.topic = gPrefs.getString("topic", DEFAULT_BEMFA_TOPIC);
    gConfig.macEth = gPrefs.getString("mac1", DEFAULT_PC_MAC_ETH);
    gConfig.macWifi = gPrefs.getString("mac2", DEFAULT_PC_MAC_WIFI);
    gConfig.hwEnabled = gPrefs.getBool("hw_en", DEFAULT_HW_PIN_ENABLED);
    gPrefs.end();
}

void saveConfig(const AppConfig &cfg) {
    gPrefs.begin("pcpower", false);
    gPrefs.putString("ssid", cfg.ssid);
    gPrefs.putString("pass", cfg.pass);
    gPrefs.putString("uid", cfg.uid);
    gPrefs.putString("topic", cfg.topic);
    gPrefs.putString("mac1", cfg.macEth);
    gPrefs.putString("mac2", cfg.macWifi);
    gPrefs.putBool("hw_en", cfg.hwEnabled);
    gPrefs.end();
}

String htmlEscape(const String &s) {
    String out;
    out.reserve(s.length());
    for (size_t i = 0; i < s.length(); ++i) {
        char c = s[i];
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

String renderPage() {
    String html;
    html.reserve(2400);
    html += "<!DOCTYPE html><html><head><meta charset='utf-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>ESP32 PC Power</title>"
            "<style>body{font-family:system-ui,sans-serif;max-width:460px;margin:20px auto;padding:0 14px;background:#111;color:#eee}"
            "input,button{width:100%;padding:10px;margin:6px 0 12px;border-radius:6px;border:1px solid #444;background:#222;color:#fff;box-sizing:border-box}"
            "button{background:#0b74de;border:none;font-weight:600;cursor:pointer}button.warn{background:#c0392b}"
            ".card{background:#1b1b1b;padding:14px;border-radius:8px;margin-bottom:16px;border:1px solid #333}"
            "label{font-size:13px;color:#bbb}small{color:#888}</style></head><body>"
            "<h2>ESP32 远程开机控制器</h2><div class='card'>";

    html += "<div><b>模式:</b> " + String(gApMode ? "配网 AP (ESP32-PC-Power)" : "已连入 Wi-Fi") + "</div>";
    if (!gApMode) {
        html += "<div><b>IP / 信号:</b> " + WiFi.localIP().toString() + " (" + String(WiFi.RSSI()) + " dBm)</div>";
        html += "<div><b>巴法云 MQTT:</b> " + String(gMqtt.connected() ? "已连接" : "未连接/待配置UID") + "</div>";
    }
    html += "<div><b>最近状态:</b> " + htmlEscape(gLastAction) + "</div></div>";

    if (!gApMode) {
        html += "<div class='card'>"
                "<form method='POST' action='/wake'><button type='submit'>发送 WoL 唤醒魔法包</button></form>";
        if (gConfig.hwEnabled) {
            html += "<form method='POST' action='/pulse'><button type='submit'>硬件短按开机/关机 (350ms)</button></form>"
                    "<form method='POST' action='/forceoff' onsubmit=\"return confirm('确认强制长按 5.5 秒断电？')\">"
                    "<button class='warn' type='submit'>硬件强制关机 (5.5s)</button></form>";
        }
        html += "</div>";
    }

    html += "<div class='card'><form method='POST' action='/save'>"
            "<label>Wi-Fi 名称 (SSID)</label><input name='ssid' value='" + htmlEscape(gConfig.ssid) + "' required>"
            "<label>Wi-Fi 密码</label><input name='pass' type='password' placeholder='留空表示不变或无密码' value='" + htmlEscape(gConfig.pass) + "'>"
            "<label>巴法云私钥 (UID)</label><input name='uid' value='" + htmlEscape(gConfig.uid) + "' placeholder='从 cloud.bemfa.com 复制'>"
            "<label>巴法云主题 (推荐 006 结尾，如 pcpower006)</label><input name='topic' value='" + htmlEscape(gConfig.topic) + "'>"
            "<label>主目标 MAC (有线网卡)</label><input name='mac1' value='" + htmlEscape(gConfig.macEth) + "'>"
            "<label>备用 MAC (可选，如 Wi-Fi 网卡)</label><input name='mac2' value='" + htmlEscape(gConfig.macWifi) + "'>"
            "<label><input style='width:auto;margin-right:8px' type='checkbox' name='hw_en' value='1' " +
            String(gConfig.hwEnabled ? "checked" : "") + ">启用硬件光耦针脚 (GPIO4)</label><br>"
            "<button type='submit'>保存配置并重启</button></form></div></body></html>";
    return html;
}

void setupWebRoutes() {
    gWeb.on("/", HTTP_GET, []() { gWeb.send(200, "text/html", renderPage()); });
    gWeb.on("/wake", HTTP_POST, []() {
        triggerWake();
        gWeb.sendHeader("Location", "/");
        gWeb.send(303);
    });
    gWeb.on("/pulse", HTTP_POST, []() {
        startHardwarePulse(kPulseShortMs);
        gLastAction = "Web HW short pulse";
        gWeb.sendHeader("Location", "/");
        gWeb.send(303);
    });
    gWeb.on("/forceoff", HTTP_POST, []() {
        startHardwarePulse(kPulseForceOffMs);
        gLastAction = "Web HW 5.5s force-off";
        gWeb.sendHeader("Location", "/");
        gWeb.send(303);
    });
    gWeb.on("/save", HTTP_POST, []() {
        AppConfig next = gConfig;
        if (gWeb.hasArg("ssid")) next.ssid = gWeb.arg("ssid");
        if (gWeb.hasArg("pass") && gWeb.arg("pass").length() > 0) next.pass = gWeb.arg("pass");
        if (gWeb.hasArg("uid")) next.uid = gWeb.arg("uid");
        if (gWeb.hasArg("topic")) next.topic = gWeb.arg("topic");
        if (gWeb.hasArg("mac1")) next.macEth = gWeb.arg("mac1");
        if (gWeb.hasArg("mac2")) next.macWifi = gWeb.arg("mac2");
        next.hwEnabled = gWeb.hasArg("hw_en");

        next.ssid.trim();
        next.uid.trim();
        next.topic.trim();
        next.macEth.trim();
        next.macWifi.trim();

        saveConfig(next);
        gWeb.send(200, "text/html",
                  "<html><meta charset='utf-8'><body><h3>已保存，ESP32 正在重启...</h3></body></html>");
        delay(600);
        ESP.restart();
    });
    gWeb.onNotFound([]() {
        gWeb.sendHeader("Location", "/");
        gWeb.send(302);
    });
    gWeb.begin();
}

void startSetupAp() {
    gApMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP(kSetupApSsid);
    delay(200);
    IPAddress apIp = WiFi.softAPIP();
    gDns.start(53, "*", apIp);
    gDnsRunning = true;
    Serial.printf("[AP] Setup portal active: SSID='%s' URL=http://%s/\n",
                  kSetupApSsid, apIp.toString().c_str());
}

bool connectWifi() {
    if (gConfig.ssid.length() == 0) return false;

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(gConfig.ssid.c_str(), gConfig.pass.c_str());
    Serial.printf("[WIFI] Connecting to '%s'", gConfig.ssid.c_str());

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < kWifiConnectTimeoutMs) {
        delay(250);
        Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[WIFI] Connected! IP=%s Mask=%s GW=%s\n",
                      WiFi.localIP().toString().c_str(),
                      WiFi.subnetMask().toString().c_str(),
                      WiFi.gatewayIP().toString().c_str());
        return true;
    }
    Serial.println("[WIFI] Connection timed out, falling back to setup AP.");
    return false;
}

void ensureMqtt() {
    if (gApMode || WiFi.status() != WL_CONNECTED) return;
    if (gConfig.uid.length() == 0 || gConfig.topic.length() == 0) return;
    if (gMqtt.connected()) return;

    uint32_t now = millis();
    if (now - gLastReconnectMs < kReconnectIntervalMs) return;
    gLastReconnectMs = now;

    Serial.printf("[MQTT] Connecting to %s:%u (topic=%s)...\n",
                  kBemfaHost, kBemfaPort, gConfig.topic.c_str());
    if (gMqtt.connect(gConfig.uid.c_str())) {
        gMqtt.subscribe(gConfig.topic.c_str());
        publishFeedback("online");
        Serial.println("[MQTT] Connected and subscribed.");
    } else {
        Serial.printf("[MQTT] Failed, rc=%d\n", gMqtt.state());
    }
}

} // namespace

void setup() {
    // Keep optocoupler pin LOW before setting OUTPUT so boot never triggers a power press.
    digitalWrite(kPwrSwPin, LOW);
    pinMode(kPwrSwPin, OUTPUT);

    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== ESP32 PC Power Controller (Bemfa + WoL + Optocoupler) ===");

    loadConfig();
    if (!connectWifi()) {
        startSetupAp();
    } else {
        gMqtt.setServer(kBemfaHost, kBemfaPort);
        gMqtt.setCallback(mqttCallback);
    }

    setupWebRoutes();
}

void loop() {
    updateHardwarePulse();

    if (gDnsRunning) gDns.processNextRequest();
    gWeb.handleClient();

    if (!gApMode) {
        ensureMqtt();
        gMqtt.loop();
    }
    delay(2);
}
