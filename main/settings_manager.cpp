#include "settings_manager.h"
#include "safe_file.h"
#include "usb_msc.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <esp_log.h>
#include <esp_random.h>

static const char *TAG = "Settings";
static const char *BASE_DIR = "/sdcard/settings";

SettingsManager g_settings;

static std::map<std::string, std::string> s_cache;
static std::mutex s_cacheMutex;

bool SettingsManager::begin() {
    mkdir(BASE_DIR, 0777);
    ESP_LOGI(TAG, "Settings directory: %s", BASE_DIR);
    return true;
}

std::string SettingsManager::get(const std::string &key) {
    std::lock_guard<std::mutex> lock(s_cacheMutex);
    auto it = s_cache.find(key);
    if (it != s_cache.end()) return it->second;
    // U盘模式期间卡归电脑, 不能 fopen。未缓存的键按空值处理(退出后会
    // invalidateCache, 下次读取重新从 SD 拿)。
    if (usbMscActive()) return "";
    std::string path = std::string(BASE_DIR) + "/" + key;
    repairSafeWriteFile(path);
    FILE *f = fopen(path.c_str(), "r");
    if (!f) {
        // Cache the miss too: most keys are never written, and settings are only
        // ever created through set() (which updates the cache), so an absent key
        // stays absent. Without this, every read of such a key paid 3 stat() calls
        // plus a failed fopen on the SD card.
        s_cache[key] = "";
        return "";
    }
    std::string val;
    char buf[256];
    int n;
    while ((n = fread(buf, 1, sizeof(buf) - 1, f)) > 0) {
        buf[n] = 0;
        val += buf;
    }
    fclose(f);
    s_cache[key] = val;
    return val;
}

void SettingsManager::set(const std::string &key, const std::string &val) {
    std::lock_guard<std::mutex> lock(s_cacheMutex);
    if (usbMscActive()) {
        // 卡归电脑: 只更新内存, 不落盘。退出 U 盘模式后 invalidateCache 会丢弃它,
        // 避免用设备侧的旧值覆盖电脑刚改过的文件。
        s_cache[key] = val;
        return;
    }
    mkdir(BASE_DIR, 0777);
    std::string path = std::string(BASE_DIR) + "/" + key;
    if (!safeWriteFile(path, val)) {
        ESP_LOGE(TAG, "Failed to write %s", path.c_str());
        return;
    }
    s_cache[key] = val;
}

std::string SettingsManager::getString(const std::string &key, const std::string &def) {
    std::string v = get(key);
    return v.empty() ? def : v;
}

void SettingsManager::setString(const std::string &key, const std::string &val) {
    set(key, val);
}

void SettingsManager::erase(const std::string &key) {
    std::lock_guard<std::mutex> lock(s_cacheMutex);
    s_cache.erase(key);
    if (usbMscActive()) return;  // 卡归电脑, 不能删文件
    std::string path = std::string(BASE_DIR) + "/" + key;
    remove(path.c_str());
}

void SettingsManager::invalidateCache() {
    std::lock_guard<std::mutex> lock(s_cacheMutex);
    s_cache.clear();
}

// Convenience accessors
std::string SettingsManager::flomoEmail() { return get("flomo_email"); }
std::string SettingsManager::flomoPassword() { return get("flomo_pass"); }
std::string SettingsManager::flomoToken() { return get("flomo_token"); }
std::string SettingsManager::webdavUrl() { return get("webdav_url"); }
std::string SettingsManager::webdavUsername() { return get("webdav_user"); }
std::string SettingsManager::webdavPassword() { return get("webdav_pass"); }
std::string SettingsManager::deepseekKey() { return get("deepseek_key"); }
std::string SettingsManager::polishPrompt() { return get("polish_prompt"); }
std::string SettingsManager::personalExperience() { return get("personal_exp"); }
std::string SettingsManager::personalHobbies() { return get("personal_hob"); }
std::string SettingsManager::wifiSsid() { return get("wifi_ssid"); }
std::string SettingsManager::wifiPassword() { return get("wifi_pass"); }
std::string SettingsManager::xiaozhiOtaUrl() { return getString("xiaozhi_ota_url", "https://api.tenclass.net/xiaozhi/ota/"); }
std::string SettingsManager::voiceAsrService() { return getString("voice_asr_service", "xiaozhi"); }
std::string SettingsManager::baiduAsrApiKey() { return get("baidu_asr_api_key"); }
std::string SettingsManager::baiduAsrSecretKey() { return get("baidu_asr_secret_key"); }

std::string SettingsManager::clientId() {
    std::string id = getString("xiaozhi_client_id");
    if (id.empty()) {
        // UUID v4, persisted so the xiaozhi server keeps identifying the same device.
        uint8_t u[16];
        esp_fill_random(u, sizeof(u));
        u[6] = (u[6] & 0x0F) | 0x40;  // version 4
        u[8] = (u[8] & 0x3F) | 0x80;  // variant 1
        char buf[37];
        snprintf(buf, sizeof(buf),
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                 u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        id = buf;
        setString("xiaozhi_client_id", id);
    }
    return id;
}

void SettingsManager::setFlomoEmail(const std::string &v) { set("flomo_email", v); }
void SettingsManager::setFlomoPassword(const std::string &v) { set("flomo_pass", v); }
void SettingsManager::setFlomoToken(const std::string &v) { set("flomo_token", v); }
void SettingsManager::setWebdavUrl(const std::string &v) { set("webdav_url", v); }
void SettingsManager::setWebdavUsername(const std::string &v) { set("webdav_user", v); }
void SettingsManager::setWebdavPassword(const std::string &v) { set("webdav_pass", v); }
void SettingsManager::setDeepseekKey(const std::string &v) { set("deepseek_key", v); }
void SettingsManager::setPolishPrompt(const std::string &v) { set("polish_prompt", v); }
void SettingsManager::setPersonalExperience(const std::string &v) { set("personal_exp", v); }
void SettingsManager::setPersonalHobbies(const std::string &v) { set("personal_hob", v); }
void SettingsManager::setWifiSsid(const std::string &v) { set("wifi_ssid", v); }
void SettingsManager::setWifiPassword(const std::string &v) { set("wifi_pass", v); }
std::string SettingsManager::timezone() { return get("timezone"); }
std::string SettingsManager::ntpServer() { return get("ntp_server"); }
void SettingsManager::setTimezone(const std::string &v) { set("timezone", v); }
void SettingsManager::setNtpServer(const std::string &v) { set("ntp_server", v); }
bool SettingsManager::autoSave() { return get("auto_save") == "1"; }
bool SettingsManager::autoSleep() { return get("auto_sleep") != "0"; }  // default on
bool SettingsManager::sleepScreen() { return get("sleep_screen") == "1"; }  // default off(白屏)
bool SettingsManager::markdownRender() { return get("md_render") != "0"; }  // default on
bool SettingsManager::firstLineIndent() { return get("first_line_indent") == "1"; }  // default off
std::string SettingsManager::lineSpacingMode() { return getString("line_spacing", "normal"); }
int SettingsManager::lineSpacingGap() {
    std::string v = lineSpacingMode();
    if (v == "compact") return 2;
    if (v == "loose") return 8;
    if (v == "wide") return 12;
    return 4;  // normal(默认,保持原有行距)
}
bool SettingsManager::showLineNumbers() { return get("show_line_numbers") == "1"; }  // default off
bool SettingsManager::viMode() { return get("vi_mode") == "1"; }  // default off
bool SettingsManager::versionHistory() { return get("version_history") == "1"; }  // default off
bool SettingsManager::recoveryDraft() { return get("recovery_draft") != "0"; }  // default on
bool SettingsManager::verticalReferenceLine() { return get("vertical_ref_line") == "1"; }  // default off
bool SettingsManager::nightMode() { return get("night_mode") == "1"; }  // default off

int SettingsManager::fontSize() {
    std::string v = get("font_size");
    // 小字号槽位已从 16pt(wenquanyi) 换为 18pt(FontLibrary18), 存量设置迁移
    if (v == "18" || v == "16") return 18;
    if (v == "22") return 22;
    return 22;
}

std::string SettingsManager::appMode() { return getString("app_mode", "journal"); }

std::string SettingsManager::homeView() { return getString("home_view", "week"); }

std::string SettingsManager::inputMode() { return getString("input_mode", "normal"); }
std::string SettingsManager::imeFuzzy() { return getString("ime_fuzzy", "zcs"); }
std::string SettingsManager::imeVMode() { return getString("ime_v_mode", "kaomoji"); }
std::string SettingsManager::imePredictMode() { return getString("ime_predict_mode", "always"); }
bool SettingsManager::imeSentence() { return getString("ime_sentence", "1") == "1"; }
bool SettingsManager::imeDocContext() { return getString("ime_doc_context", "1") == "1"; }
bool SettingsManager::imeCandidateHighlight() { return getString("ime_candidate_highlight", "0") == "1"; }
std::string SettingsManager::letterSelKey() { return getString("letter_sel_key", "off"); }
bool SettingsManager::imeFuncCommit() { return getString("ime_func_commit", "0") == "1"; }
std::string SettingsManager::imeFuncCommitKey(int slot) {
    static const char *kDefaults[5] = { "space", "lalt", "lctrl", "tab", "lshift" };
    if (slot < 0 || slot >= 5) return "space";
    return getString("ime_func_key" + std::to_string(slot + 1), kDefaults[slot]);
}
bool SettingsManager::imeDebug() { return getString("ime_debug", "0") == "1"; }
std::string SettingsManager::editorOrientation() { return getString("editor_orientation", "horizontal"); }
std::string SettingsManager::verticalReferenceLineStyle() { return getString("vertical_ref_line_style", "solid"); }

bool SettingsManager::typingClickEnabled() { return getString("click_enabled", "1") != "0"; }

std::string SettingsManager::clickChineseMode() { return getString("click_chinese", "key"); }

int SettingsManager::typingClickVolume() {
    std::string v = get("click_volume");
    if (v.empty()) return 80;
    int n = atoi(v.c_str());
    if (n < 0 || n > 100) return 80;
    return n;
}

std::string SettingsManager::typingClickTimbre() { return getString("click_timbre", "mx_brown_pbt"); }
