// mintvpro — desk clock for the GeekMagic SmallTV Pro.
//
// Wi-Fi: an access point with a setup form on first boot (mianesp WiFiManager),
//        then SNTP. The button's 10 s hold forgets the network and reopens it.
// OTA: POST the .bin to /firmware (see WebApi.h).
// Touch key: tap steps the backlight dimmer, wrapping to brightest (saved in NVS);
//            hold 10 s within a minute of power-on clears Wi-Fi and reboots into provisioning.
// Sunrise/sunset: computed locally for the configured location (VFD day/night marks).
// Settings (time, face, location, MQTT): web page at /, or GET/POST /config.
// Faces: nixie tubes or a VCR-style VFD, drawn from art made by tools/nixie and
// tools/vfd.
// Readings below the time: grid power and outside temperature from Node-RED MQTT topics.

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <string>
#include <sys/time.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "ClockFace.h"
#include "Display.h"
#include "LogBuffer.h"
#include "MqttClient.h"
#include "NetWatch.h"
#include "NvsStorageManager.h"
#include "Settings.h"
#include "Sun.h"
#include "Temperature.h"
#include "Text.h"
#include "TouchKey.h"
#include "WebApi.h"
#include "WifiManager.h"

namespace {

const char* TAG = "clock";

// The access point the clock offers while it has no network: the build-time
// hostname, so what a phone lists is the name the README and the page use.
constexpr char kPortalSsid[] = CONFIG_CLOCK_HOSTNAME "-setup";

constexpr uint32_t kBrightness[] = {40, 120, 300, 600, 1023};
constexpr int kLevels = sizeof(kBrightness) / sizeof(kBrightness[0]);
constexpr TickType_t kResetHold = pdMS_TO_TICKS(10000);
// Wi-Fi reset by touch is only armed just after power-on, so a stuck or phantom
// touch while running can't wipe the credentials.
constexpr TickType_t kResetWindow = pdMS_TO_TICKS(60000);
constexpr TickType_t kOtaVerifyTimeout = pdMS_TO_TICKS(120000);
// WiFiManager retries on every disconnect, but has been seen to stay off the
// network; a software restart recovers it and keeps the RTC log for /log?prev.
constexpr TickType_t kOfflineRestart = pdMS_TO_TICKS(3 * 60 * 1000);

std::atomic<NetState> s_net{NetState::Connecting};

// Mirrors of the settings the main loop reads, written by /config's onChange
// hooks on the HTTP task.
std::atomic<Face> s_face{Face::Vfd};
std::atomic<double> s_latitude{0};
std::atomic<double> s_longitude{0};
std::atomic<bool> s_sunsetDirty{false};
std::atomic<time_t> s_lastSync{0};

// SNTP re-syncs hourly (CONFIG_LWIP_SNTP_UPDATE_DELAY), so allow a couple of misses.
constexpr time_t kSyncFreshS = 3 * 3600;

void onTimeSync(struct timeval* tv) { s_lastSync = tv->tv_sec; }

void applyTz(const std::string& tz) {
    setenv("TZ", tz.c_str(), 1);
    tzset();
}

// NvsStorageManager treats these as success without erasing, leaving NVS
// uninitialised (e.g. a partition left over from previous firmware).
void initNvs() {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

void onIpEvent(void*, esp_event_base_t base, int32_t id, void*) {
    if (base != IP_EVENT || id != IP_EVENT_STA_GOT_IP) return;
    s_net = NetState::Online;
    NetWatch::nudge();  // the link is back; do not wait out the interval
}

void onWifiEvent(void*, esp_event_base_t, int32_t id, void* data) {
    if (id != WIFI_EVENT_STA_DISCONNECTED) return;
    const auto* ev = static_cast<const wifi_event_sta_disconnected_t*>(data);
    ESP_LOGW(TAG, "Wi-Fi disconnected, reason %d, rssi %d", ev->reason, ev->rssi);
    NetWatch::linkLost();
    NetState online = NetState::Online;
    s_net.compare_exchange_strong(online, NetState::Connecting);
}

bool otaPendingVerify() {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

int loadBrightness(NvsStorageManager& nvs) {
    std::string v;
    if (!nvs.retrieve("bright", v)) return kLevels - 2;
    const int level = text::toInt(v).value_or(-1);
    return (level >= 0 && level < kLevels) ? level : kLevels - 2;
}

}  // namespace

extern "C" void app_main(void) {
    LogBuffer::install();
    if (g_repartition_magic == 0xC0DE) {
        ESP_LOGW(TAG, "last repartition attempt stopped at crumb %u", static_cast<unsigned>(g_repartition_crumb));
        g_repartition_magic = 0;
    }
    initNvs();
    static NvsStorageManager nvs;
    static Settings settings(nvs);
    settings.log();
    applyTz(settings.tz);
    s_latitude = text::toDouble(settings.latitude).value_or(0);
    s_longitude = text::toDouble(settings.longitude).value_or(0);
    settings.onChange("tz", [] {
        applyTz(settings.tz);
        s_sunsetDirty = true;
    });
    s_face = Face(settings.face);
    settings.onChange("face", [] { s_face = Face(settings.face); });
    settings.onChange("latitude", [] {
        s_latitude = text::toDouble(settings.latitude).value_or(0);
        s_sunsetDirty = true;
    });
    settings.onChange("longitude", [] {
        s_longitude = text::toDouble(settings.longitude).value_or(0);
        s_sunsetDirty = true;
    });
    settings.onChange("net_check", [] { NetWatch::setTargets(settings.netCheck.c_str()); });
    static Display display;
    display.init();

    int level = loadBrightness(nvs);
    ESP_LOGI(TAG, "brightness level %d from NVS", level);
    display.setBrightness(kBrightness[level]);

    FaceState face;
    face.face = s_face;
    face.message = "STARTING";
    display.render([&](Band& b) { drawClockFace(b, face); });

    static WiFiManager wifi(nvs, onIpEvent, nullptr, false, /*ap_portal=*/true, kPortalSsid);
    // Build-time hostname only seeds a fresh device; after that the page owns it.
    // The MQTT identity follows the same name, so a second clock flashed from this
    // tree does not share (and fight over) one LWT topic.
    std::string host;
    if (!nvs.retrieve("hostname", host)) {
        host = CONFIG_CLOCK_HOSTNAME;
        wifi.configSetHostName(host);
    }
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onWifiEvent, nullptr));

    static WifiWebContext webCtx(&wifi);
    static TouchKey key;
    static WebApi web(&webCtx, settings, key, display);
    web.setPaint([&face](Band& b) { drawClockFace(b, face); });
    // Started by the loop once the clock has an address: port 80 belongs to
    // whoever binds it first, and the setup portal binds it too.

    wifi_config_t sta = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &sta) == ESP_OK && sta.sta.ssid[0] == '\0') {
        s_net = NetState::Unprovisioned;
    }

    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    sntp_cfg.sync_cb = onTimeSync;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&sntp_cfg));

    static const std::string mqttUri = settings.mqttUri();
    static esp_mqtt_client_config_t mqttCfg = {};
    mqttCfg.broker.address.uri = mqttUri.c_str();
    static MqttClient mqtt(mqttCfg, host);
    Temperature::attach(mqtt, settings.gridTopic, settings.outsideTopic);  // queued; replayed on connect
    bool mqttStarted = false;

    key.init();
    NetWatch::start(settings.netCheck.c_str());

    FaceState shown;
    bool wasPressed = false;
    bool webUp = false;
    // A failed start is retried a second later: the portal closes a beat after
    // the address arrives, and asking every loop turned that into a page of
    // errors in the log.
    TickType_t webRetryAt = 0;
    TickType_t pressStart = 0;
    bool otaPending = otaPendingVerify();
    TickType_t lastOnline = xTaskGetTickCount();
    int sunsetDay = -1;
    time_t sunriseAt = 0, sunsetAt = 0;

    while (true) {
        const TickType_t tick = xTaskGetTickCount();
        const bool pressed = key.pressed();
        // Step on press, not release, so the screen reacts under the finger.
        if (pressed && !wasPressed) {
            pressStart = tick;
            level = (level + kLevels - 1) % kLevels;
            display.setBrightness(kBrightness[level]);
            nvs.store("bright", std::to_string(level));
            ESP_LOGI(TAG, "brightness level %d", level);
        }
        const TickType_t held = pressed ? tick - pressStart : 0;
        wasPressed = pressed;

        if (!mqttStarted && s_net == NetState::Online) {
            mqtt.start();
            mqttStarted = true;
        }

        if (s_net == NetState::Online) {
            lastOnline = tick;
            if (!webUp && tick >= webRetryAt) {
                webUp = web.start() == ESP_OK;
                if (!webUp) {
                    ESP_LOGE(TAG, "web server failed to start, OTA unavailable");
                    webRetryAt = tick + pdMS_TO_TICKS(1000);
                }
            }
        } else if (webUp) {
            // Let go of port 80 before the portal asks for it: a clock whose
            // router has gone opens its access point after a run of failed joins,
            // and the first server to bind answers 192.168.4.1 with this page.
            if (web.stop() == ESP_OK) {
                webUp = false;
            } else {
                ESP_LOGW(TAG, "web server did not stop; the portal may not get port 80");
            }
        }

        if (s_net == NetState::Connecting && tick - lastOnline > kOfflineRestart) {
            // Not while the setup access point is up: a restart would drop it in
            // the middle of someone typing their password.
            if (WiFiManager::portalActive()) {
                lastOnline = tick;
            } else {
                ESP_LOGE(TAG, "offline for 3 min, restarting");
                esp_restart();
            }
        }

        if (otaPending && s_net == NetState::Online) {
            ESP_LOGI(TAG, "OTA image verified (got IP), cancelling rollback");
            esp_ota_mark_app_valid_cancel_rollback();
            otaPending = false;
        } else if (otaPending && tick > kOtaVerifyTimeout) {
            ESP_LOGE(TAG, "no IP within 120 s of OTA boot, rolling back");
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }

        time_t now = time(nullptr);
        localtime_r(&now, &face.now);
        // A short dark tick off the top of every second, like a clock that is
        // running: the colon is off for the first 120 ms of each second.
        timeval tv = {};
        gettimeofday(&tv, nullptr);
        face.colonDark = tv.tv_usec < 200 * 1000;
        // RTC keeps time across soft resets, so a plausible year means synced.
        face.timeValid = face.now.tm_year + 1900 >= 2025;
        face.net = s_net;
        face.internet = NetWatch::up();
        face.face = s_face;
        if (face.timeValid && (face.now.tm_yday != sunsetDay || s_sunsetDirty.exchange(false))) {
            face.hasSunset = sunTimesFor(now, s_latitude, s_longitude, sunriseAt, sunsetAt);
            if (face.hasSunset) localtime_r(&sunsetAt, &face.sunset);
            sunsetDay = face.now.tm_yday;
            ESP_LOGI(TAG, "sunset %02d:%02d", face.sunset.tm_hour, face.sunset.tm_min);
        }
        face.isDay = face.hasSunset && now >= sunriseAt && now < sunsetAt;
        face.sunsetSoon = face.hasSunset && now < sunsetAt && sunsetAt - now <= 3600;
        face.synced = s_lastSync != 0 && now - s_lastSync < kSyncFreshS;
        face.hasGrid = Temperature::latest(Temperature::Probe::Grid, face.gridTenths, face.gridTrend);
        face.hasOutside =
            Temperature::latest(Temperature::Probe::Outside, face.outsideTenths, face.outsideTrend);

        if (pressed && held >= kResetHold && pressStart < kResetWindow) {
            face.message = "WIFI RESET";
            display.render([&](Band& b) { drawClockFace(b, face); });
            ESP_LOGW(TAG, "touch held 10 s: clearing Wi-Fi credentials");
            wifi.clear();  // reboots
        } else if (face.net == NetState::Unprovisioned || WiFiManager::portalActive()) {
            face.message = "WIFI SETUP";
        } else if (!face.timeValid) {
            face.message = face.net == NetState::Online ? "NTP SYNC..." : "WIFI...";
        } else if (!face.internet && NetWatch::downForS() >= 60) {
            // A minute down is worth the date; shorter gaps are the lamp only.
            face.message = "NO INTERNET";
        } else {
            face.message.clear();
        }

        if (!(face == shown)) {
            // The colon alone changing repaints only the bands it sits in: a whole
            // frame twice a second is a visible shimmer at this pixel clock.
            FaceState probe = face;
            probe.colonDark = shown.colonDark;
            if (probe == shown) {
                const auto colon = [&](Band& b) { drawClockFace(b, face); };
                display.renderStrip(40, colon);
                display.renderStrip(80, colon);
            } else {
                display.render([&](Band& b) { drawClockFace(b, face); });
            }
            shown = face;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
