#include "screen_settings.h"
#include "clipboard.h"
#include "font_renderer.h"
#include "settings_manager.h"
#include "journal_storage.h"
#include "journal_template.h"
#include "markdown_render.h"
#include "wifi_manager.h"
#include "flomo_client.h"
#include "ime/IME.h"
#include "pcf85063.h"
#include "quick_edit.h"
#include "file_edit.h"
#include "typing_click.h"
#include "ui_helpers.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <set>
#include <utility>
#include <vector>
#include <esp_timer.h>
#include <esp_sntp.h>
#include <sys/stat.h>

extern u8g2_t *g_u8g2;

extern "C" {
    extern void u8g2_SetDrawColor(void *u8g2, int color);
    extern void u8g2_DrawBox(void *u8g2, int x, int y, int w, int h);
    extern void u8g2_DrawHLine(void *u8g2, int x, int y, int w);
    extern void u8g2_DrawFrame(void *u8g2, int x, int y, int w, int h);
}

static const char *appModeLabel(const std::string &mode) {
    if (mode == "quick") return "快捷编辑";
    if (mode == "file") return "文件编辑";
    return "个人日记";
}

static std::string nextAppMode(const std::string &mode) {
    if (mode == "journal") return "quick";
    if (mode == "quick") return "file";
    return "journal";
}

// ── Settings state ────────────────────────────────────────────────────────
// 设置项按分组排列; 分组标题只占一行显示, 不参与选择。
enum SettingsGroup {
    SG_MODE, SG_EDITOR, SG_IME, SG_FILE, SG_CONNECT, SG_ACCOUNT, SG_PERSONAL, SG_COUNT
};

struct SettingField {
    const char *key;
    const char *label;
    bool masked;
    bool action;
    SettingsGroup group;
};

static const SettingField SETTINGS_FIELDS[] = {
    // 模式设置
    {"_app_mode", "工作模式", false, true, SG_MODE},
    {"_journal_template", "日记模板", false, true, SG_MODE},
    {"_journal_template_preview", "模板预览", false, true, SG_MODE},
    {"weather_city", "天气地区", false, false, SG_MODE},
    {"_home_view", "主页视图", false, true, SG_MODE},
    {"_input_mode", "输入模式", false, true, SG_MODE},
    {"night_mode", "夜间模式", false, false, SG_MODE},
    {"click_enabled", "打字音效", false, false, SG_MODE},
    {"_click_chinese", "中文音效触发", false, true, SG_MODE},
    {"_click_volume", "打字音效音量", false, true, SG_MODE},
    {"_click_timbre", "打字音效音色", false, true, SG_MODE},
    {"auto_sleep", "自动休眠", false, false, SG_MODE},
    {"sleep_screen", "休眠保留画面", false, false, SG_MODE},
    // 文本编辑器
    {"_editor_orientation", "文字方向", false, true, SG_EDITOR},
    {"vertical_ref_line", "竖排参考线", false, false, SG_EDITOR},
    {"_vertical_ref_line_style", "参考线样式", false, true, SG_EDITOR},
    {"auto_save", "自动保存", false, false, SG_EDITOR},
    {"recovery_draft", "恢复草稿", false, false, SG_EDITOR},
    {"version_history", "版本历史", false, false, SG_EDITOR},
    {"md_render", "Markdown渲染", false, false, SG_EDITOR},
    {"first_line_indent", "首行缩进", false, false, SG_EDITOR},
    {"_line_spacing", "行距", false, true, SG_EDITOR},
    {"show_line_numbers", "显示行号", false, false, SG_EDITOR},
    {"vi_mode", "Vi 模式", false, false, SG_EDITOR},
    {"_font_size", "字体大小", false, true, SG_EDITOR},
    // 输入法
    {"_ime_fuzzy", "拼音模糊音", false, true, SG_IME},
    {"_ime_v_mode", "V键模式", false, true, SG_IME},
    {"_ime_predict_mode", "联想候选", false, true, SG_IME},
    {"ime_candidate_highlight", "候选高亮", false, false, SG_IME},
    {"ime_sentence", "整句候选", false, false, SG_IME},
    {"ime_doc_context", "正文词优先", false, false, SG_IME},
    {"_letter_sel_key", "字母选字按键", false, true, SG_IME},
    {"ime_func_commit", "功能键上屏", false, false, SG_IME},
    {"_ime_func_key1", "1号功能键", false, true, SG_IME},
    {"_ime_func_key2", "2号功能键", false, true, SG_IME},
    {"_ime_func_key3", "3号功能键", false, true, SG_IME},
    {"_ime_func_key4", "4号功能键", false, true, SG_IME},
    {"_ime_func_key5", "5号功能键", false, true, SG_IME},
    {"_dict_mgr", "词库管理", false, true, SG_IME},
    // 文件管理
    {"_file_mgr", "网络文件管理", false, true, SG_FILE},
    {"_usb_msc", "U盘模式", false, true, SG_FILE},
    {"file_mgr_token", "文件管理密码", true, false, SG_FILE},
    // 连接管理
    {"_bt_manage", "蓝牙设备管理", false, true, SG_CONNECT},
    {"_wifi_scan", "WiFi 扫描连接", false, true, SG_CONNECT},
    {"wifi_ssid", "WiFi SSID", false, false, SG_CONNECT},
    {"wifi_pass", "WiFi 密码", false, false, SG_CONNECT},
    {"timezone", "时区(如CST-8)", false, false, SG_CONNECT},
    {"ntp_server", "NTP服务器", false, false, SG_CONNECT},
    {"_sync_time", "网络同步时间", false, true, SG_CONNECT},
    // 账号相关
    {"_voice_asr_service", "语音识别服务", false, true, SG_ACCOUNT},
    {"baidu_asr_api_key", "百度Api Key", false, false, SG_ACCOUNT},
    {"baidu_asr_secret_key", "百度Secret Key", true, false, SG_ACCOUNT},
    {"deepseek_key", "Deepseek Key", false, false, SG_ACCOUNT},
    {"_polish_prompt", "润色提示词", false, true, SG_ACCOUNT},
    {"flomo_email", "Flomo 邮箱", false, false, SG_ACCOUNT},
    {"flomo_pass", "Flomo 密码", false, false, SG_ACCOUNT},
    {"_flomo_token", "生成Flomo Token", false, true, SG_ACCOUNT},
    {"webdav_url", "WebDAV URL", false, false, SG_ACCOUNT},
    {"webdav_user", "WebDAV 用户", false, false, SG_ACCOUNT},
    {"webdav_pass", "WebDAV 密码", false, false, SG_ACCOUNT},
    // 个人信息
    {"personal_exp", "个人经历", false, false, SG_PERSONAL},
    {"personal_hob", "个人爱好", false, false, SG_PERSONAL},
};
static const int NUM_SETTINGS = sizeof(SETTINGS_FIELDS) / sizeof(SETTINGS_FIELDS[0]);

static const char *settingsGroupLabel(SettingsGroup g) {
    switch (g) {
        case SG_MODE: return "模式设置";
        case SG_EDITOR: return "文本编辑器";
        case SG_IME: return "输入法设置";
        case SG_FILE: return "文件管理";
        case SG_CONNECT: return "连接管理";
        case SG_ACCOUNT: return "账号相关";
        case SG_PERSONAL: return "个人信息";
        default: return "";
    }
}

// 打字音效与输入模式无关,只要音效打开就显示细项;竖排参考线仅在竖排时显示。
static bool fieldHidden(int idx) {
    const char *k = SETTINGS_FIELDS[idx].key;
    // 日记模板只在"个人日记"工作模式下出现
    if (strcmp(k, "_journal_template") == 0)
        return g_settings.appMode() != "journal";
    // 选了「无模板」= 关闭模板日记：预览和天气地区随之隐藏。
    if (strcmp(k, "_journal_template_preview") == 0 ||
        strcmp(k, "weather_city") == 0)
        return g_settings.appMode() != "journal" || !journalTemplateEnabled();
    if (strcmp(k, "vertical_ref_line") == 0)
        return g_settings.editorOrientation() != "vertical";
    if (strcmp(k, "_vertical_ref_line_style") == 0)
        return g_settings.editorOrientation() != "vertical" || !g_settings.verticalReferenceLine();
    if (strcmp(k, "_click_volume") == 0 || strcmp(k, "_click_timbre") == 0 ||
        strcmp(k, "_click_chinese") == 0)
        return !g_settings.typingClickEnabled();
    if (strcmp(k, "baidu_asr_api_key") == 0 || strcmp(k, "baidu_asr_secret_key") == 0)
        return g_settings.voiceAsrService() != "baidu";
    // 1..5 号功能键仅在「功能键上屏」开启时显示
    if (strncmp(k, "_ime_func_key", 13) == 0)
        return !g_settings.imeFuncCommit();
    return false;
}

// 打字机音色 key↔中文名,顺序即设置内循环顺序(与 click_samples.cpp k_sets 同步)。
// 素材是 Mechvibes 内置音色包里的 18 种轴体,同一颗轴还分 ABS/PBT 键帽、全行程与否。
struct TimbreOpt { const char *key; const char *label; };
static const TimbreOpt TIMBRE_OPTS[] = {
    {"mx_black_abs", "MX黑轴 ABS"},   {"mx_black_pbt", "MX黑轴 PBT"},
    {"mx_blue_abs", "MX青轴 ABS"},    {"mx_blue_pbt", "MX青轴 PBT"},
    {"mx_brown_abs", "MX茶轴 ABS"},   {"mx_brown_pbt", "MX茶轴 PBT"},
    {"mx_red_abs", "MX红轴 ABS"},     {"mx_red_pbt", "MX红轴 PBT"},
    {"cream_travel", "奶油轴 全行程"}, {"nk_cream", "NK奶油轴"},
    {"holy_pandas", "圣熊猫"},         {"eg_crystal", "EG水晶紫"},
    {"eg_oreo", "EG奥利奥"},           {"turquoise", "绿松石 全行程"},
    {"mx_black_tr", "MX黑轴 全行程"},  {"mx_blue_tr", "MX青轴 全行程"},
    {"mx_brown_tr", "MX茶轴 全行程"},  {"topre_purple", "静电容紫 PBT"},
};
static int timbreIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(TIMBRE_OPTS) / sizeof(TIMBRE_OPTS[0])); i++)
        if (strcmp(k, TIMBRE_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *timbreNext(int idx) {
    int n = (int)(sizeof(TIMBRE_OPTS) / sizeof(TIMBRE_OPTS[0]));
    return TIMBRE_OPTS[(idx + 1) % n].key;
}
// 中文音效触发 key↔中文名(顺序即循环顺序)
static const TimbreOpt CLICK_CHINESE_OPTS[] = {
    {"key", "按键触发"}, {"count", "上屏触发(按字数)"}, {"single", "上屏触发(单声)"},
};
static int clickChineseIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(CLICK_CHINESE_OPTS) / sizeof(CLICK_CHINESE_OPTS[0])); i++)
        if (strcmp(k, CLICK_CHINESE_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *clickChineseNext(int idx) {
    int n = (int)(sizeof(CLICK_CHINESE_OPTS) / sizeof(CLICK_CHINESE_OPTS[0]));
    return CLICK_CHINESE_OPTS[(idx + 1) % n].key;
}
// 竖排参考线样式 key↔中文名
static const TimbreOpt VERTICAL_REF_LINE_STYLE_OPTS[] = {
    {"solid", "实线"}, {"dash", "虚线"}, {"dot", "点状虚线"},
};
static int verticalRefLineStyleIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(VERTICAL_REF_LINE_STYLE_OPTS) / sizeof(VERTICAL_REF_LINE_STYLE_OPTS[0])); i++)
        if (strcmp(k, VERTICAL_REF_LINE_STYLE_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *verticalRefLineStyleNext(int idx) {
    int n = (int)(sizeof(VERTICAL_REF_LINE_STYLE_OPTS) / sizeof(VERTICAL_REF_LINE_STYLE_OPTS[0]));
    return VERTICAL_REF_LINE_STYLE_OPTS[(idx + 1) % n].key;
}
// 正文行距 key↔中文名(顺序即循环顺序)
static const TimbreOpt LINE_SPACING_OPTS[] = {
    {"compact", "紧凑"}, {"normal", "标准"}, {"loose", "宽松"}, {"wide", "超宽"},
};
static int lineSpacingIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(LINE_SPACING_OPTS) / sizeof(LINE_SPACING_OPTS[0])); i++)
        if (strcmp(k, LINE_SPACING_OPTS[i].key) == 0) return i;
    return 1;  // 默认标准
}
static const char *lineSpacingNext(int idx) {
    int n = (int)(sizeof(LINE_SPACING_OPTS) / sizeof(LINE_SPACING_OPTS[0]));
    return LINE_SPACING_OPTS[(idx + 1) % n].key;
}
// 语音识别服务 key↔中文名
static const TimbreOpt VOICE_ASR_SERVICE_OPTS[] = {
    {"xiaozhi", "小智"}, {"baidu", "百度"},
};
static int voiceAsrServiceIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(VOICE_ASR_SERVICE_OPTS) / sizeof(VOICE_ASR_SERVICE_OPTS[0])); i++)
        if (strcmp(k, VOICE_ASR_SERVICE_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *voiceAsrServiceNext(int idx) {
    int n = (int)(sizeof(VOICE_ASR_SERVICE_OPTS) / sizeof(VOICE_ASR_SERVICE_OPTS[0]));
    return VOICE_ASR_SERVICE_OPTS[(idx + 1) % n].key;
}
// 拼音模糊音设置: key 是 settings 文件值,label 是设置页显示
static const TimbreOpt IME_FUZZY_OPTS[] = {
    {"zcs", "z/zh c/ch s/sh"},
    {"zcs,nl", "+ n/l"},
    {"zcs,eneng,ining", "+ 前后鼻音"},
    {"all", "全部"},
    {"off", "关闭"},
};
static int imeFuzzyIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(IME_FUZZY_OPTS) / sizeof(IME_FUZZY_OPTS[0])); i++)
        if (strcmp(k, IME_FUZZY_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *imeFuzzyNext(int idx) {
    int n = (int)(sizeof(IME_FUZZY_OPTS) / sizeof(IME_FUZZY_OPTS[0]));
    return IME_FUZZY_OPTS[(idx + 1) % n].key;
}
static const TimbreOpt IME_PREDICT_OPTS[] = {
    {"always", "总是"}, {"space", "空格后"}, {"off", "关闭"},
};
static int imePredictIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(IME_PREDICT_OPTS) / sizeof(IME_PREDICT_OPTS[0])); i++)
        if (strcmp(k, IME_PREDICT_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *imePredictNext(int idx) {
    int n = (int)(sizeof(IME_PREDICT_OPTS) / sizeof(IME_PREDICT_OPTS[0]));
    return IME_PREDICT_OPTS[(idx + 1) % n].key;
}
// v 键模式: 裸 v 直接进入的模式; key 是 settings 值
static const TimbreOpt IME_V_MODE_OPTS[] = {
    {"kaomoji", "颜文字"}, {"number", "数字"}, {"punct", "标点符号"},
};
static int imeVModeIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(IME_V_MODE_OPTS) / sizeof(IME_V_MODE_OPTS[0])); i++)
        if (strcmp(k, IME_V_MODE_OPTS[i].key) == 0) return i;
    return 0;
}
static const char *imeVModeNext(int idx) {
    int n = (int)(sizeof(IME_V_MODE_OPTS) / sizeof(IME_V_MODE_OPTS[0]));
    return IME_V_MODE_OPTS[(idx + 1) % n].key;
}
// 字母选字触发键: 候选模式下按一下, qwertyuio 当作 1..9 选字(40% 配列)。
// 修饰键靠 bt_keyboard 的"单击"检测(组合键不会触发), off 关闭。
static const TimbreOpt LETTER_SEL_OPTS[] = {
    {"tab", "Tab键"}, {"lctrl", "左Ctrl"}, {"lwin", "左Win"}, {"lalt", "左Alt"},
    {"ralt", "右Alt"}, {"rwin", "右Win"}, {"rctrl", "右Ctrl"}, {"off", "关闭"},
};
static int letterSelIndex(const char *k) {
    for (int i = 0; i < (int)(sizeof(LETTER_SEL_OPTS) / sizeof(LETTER_SEL_OPTS[0])); i++)
        if (strcmp(k, LETTER_SEL_OPTS[i].key) == 0) return i;
    return (int)(sizeof(LETTER_SEL_OPTS) / sizeof(LETTER_SEL_OPTS[0])) - 1;  // 未知值按"关闭"
}
static const char *letterSelNext(int idx) {
    int n = (int)(sizeof(LETTER_SEL_OPTS) / sizeof(LETTER_SEL_OPTS[0]));
    return LETTER_SEL_OPTS[(idx + 1) % n].key;
}

// 浏览列表的行模型: 每个分组前插一行可折叠的组标题, 默认全部折叠。
// selection / scroll 都是行号(含组标题)。
struct SettingsRow { bool header; SettingsGroup group; int field; };
static const int MAX_SETTINGS_ROWS = NUM_SETTINGS + SG_COUNT;

static bool s_groupExpanded[SG_COUNT];  // 默认 false = 折叠

static int settingsBuildRows(SettingsRow *out, int max) {
    int n = 0;
    SettingsGroup prev = SG_COUNT;
    bool open = false;
    for (int i = 0; i < NUM_SETTINGS; i++) {
        if (fieldHidden(i)) continue;
        SettingsGroup g = SETTINGS_FIELDS[i].group;
        if (g != prev) {
            if (n < max) out[n] = {true, g, -1};
            n++;
            prev = g;
            open = s_groupExpanded[g];
        }
        if (!open) continue;
        if (n < max) out[n] = {false, g, i};
        n++;
    }
    return n;
}

static int settingsRowCount() { return settingsBuildRows(nullptr, 0); }

// 布尔型开关项:显示 开/关,Enter 在 "0"/"1" 间切换
static bool isToggleField(const char *key) {
    return strcmp(key, "auto_save") == 0 || strcmp(key, "auto_sleep") == 0 ||
           strcmp(key, "sleep_screen") == 0 || strcmp(key, "md_render") == 0 ||
           strcmp(key, "first_line_indent") == 0 || strcmp(key, "show_line_numbers") == 0 ||
           strcmp(key, "vi_mode") == 0 || strcmp(key, "version_history") == 0 ||
           strcmp(key, "recovery_draft") == 0 || strcmp(key, "vertical_ref_line") == 0 ||
           strcmp(key, "click_enabled") == 0 || strcmp(key, "night_mode") == 0 ||
           strcmp(key, "ime_sentence") == 0 ||
           strcmp(key, "ime_doc_context") == 0 || strcmp(key, "ime_candidate_highlight") == 0 ||
           strcmp(key, "ime_func_commit") == 0;
}

static bool toggleValue(const char *key) {
    std::string v = g_settings.getString(key);
    if (strcmp(key, "auto_sleep") == 0) return v != "0";  // 默认开
    if (strcmp(key, "md_render") == 0) return v != "0";   // 默认开
    if (strcmp(key, "recovery_draft") == 0) return v != "0";  // 默认开
    if (strcmp(key, "click_enabled") == 0) return v != "0";  // 默认开
    if (strcmp(key, "ime_sentence") == 0) return v != "0";  // 默认开
    if (strcmp(key, "ime_doc_context") == 0) return v != "0";  // 默认开
    if (strcmp(key, "ime_candidate_highlight") == 0) return v == "1";  // 默认关
    if (strcmp(key, "ime_func_commit") == 0) return v == "1";  // 默认关
    return v == "1";  // auto_save: 默认关
}

static bool restartRequiredField(const char *key) {
    return strcmp(key, "_ime_fuzzy") == 0 ||
           strcmp(key, "ime_sentence") == 0 ||
           strcmp(key, "ime_doc_context") == 0 ||
           strcmp(key, "ime_candidate_highlight") == 0;
}

enum SettingsScreenMode {
    SETTINGS_BROWSE,
    SETTINGS_DICT_CHOOSE,
    SETTINGS_DICT_LIST,
    SETTINGS_DICT_ADD,
    SETTINGS_TPL_LIST,
    SETTINGS_TPL_PREVIEW,
    SETTINGS_WIFI_LIST,   // WiFi 扫描结果浮层
    SETTINGS_WIFI_PASS,   // 输入所选网络密码的浮层
};

static struct {
    int selection = 0;
    int scroll = 0;
    bool editing = false;
    int editField = -1;  // 正在编辑的 SETTINGS_FIELDS 下标
    std::string editBuffer;
    int editCursor = 0;
    bool imeActive = false;
    SettingsScreenMode mode = SETTINGS_BROWSE;
    IME::UserDictKind dictKind = IME::FIXED_DICT;
    int dictSelection = 0;
    int dictScroll = 0;
    std::set<int> dictSelected;
    std::string dictAddBuffer;
    int dictAddCursor = 0;
    bool dictAddImeActive = false;
    bool dictSearching = false;
    std::string dictSearchBuffer;
    int dictSearchCursor = 0;
    bool dictSearchImeActive = false;
    std::string dictNotice;
    bool dictCacheValid = false;
    bool dictFilterCacheValid = false;
    IME::UserDictKind dictCacheKind = IME::FIXED_DICT;
    std::string dictFilterCacheQuery;
    std::vector<IME::UserEntryView> dictEntriesCache;
    std::vector<int> dictFilteredCache;
    // 日记模板选择浮层与 Markdown 预览
    std::vector<std::string> tplEntries;
    int tplSelection = 0;
    int tplScroll = 0;
    std::string tplPreviewName;
    std::vector<std::string> tplPreviewLines;
    std::vector<MdLineInfo> tplPreviewMd;
    std::vector<VRow> tplPreviewVrows;
    int tplPreviewScroll = 0;
    // WiFi 扫描连接浮层
    std::vector<WifiScanEntry> wifiEntries;  // 按信号排序、同 SSID 去重后的结果
    int wifiSelection = 0;
    int wifiScroll = 0;
    bool wifiScanRunning = false;
    bool wifiScanFailed = false;
    bool wifiWasConnected = false;   // 打开浮层前是否已联网(关闭时决定是否保留射频)
    std::string wifiPendingSsid;
    bool wifiPendingOpen = false;
    std::string wifiPassBuffer;
    int wifiPassCursor = 0;
} g_settingsState;

// 展开/隐藏子项后把选中行夹回有效范围
static void settingsClampSelection() {
    int rows = settingsRowCount();
    if (g_settingsState.selection > rows - 1)
        g_settingsState.selection = rows > 0 ? rows - 1 : 0;
}

static const char *dictKindLabel(IME::UserDictKind kind) {
    if (kind == IME::FIXED_DICT) return "固定词库";
    if (kind == IME::PREDICT_DICT) return "联想词库";
    return "动态词库";
}

static int dictKindLimit(IME::UserDictKind kind) {
    if (kind == IME::DYNAMIC_DICT) return 5000;
    if (kind == IME::PREDICT_DICT) return 2000;
    return 1000;
}

static const char *dictExportPath(IME::UserDictKind kind) {
    if (kind == IME::FIXED_DICT) return "/sdcard/settings/userdict_fixed_export.txt";
    if (kind == IME::PREDICT_DICT) return "/sdcard/settings/userpredict_export.txt";
    return "/sdcard/settings/userdict_export.txt";
}

static const char *dictImportPath(IME::UserDictKind kind) {
    if (kind == IME::FIXED_DICT) return "/sdcard/settings/userdict_fixed_import.txt";
    if (kind == IME::PREDICT_DICT) return "/sdcard/settings/userpredict_import.txt";
    return "/sdcard/settings/userdict_import.txt";
}

static const char *dictImportErrorPath(IME::UserDictKind kind) {
    if (kind == IME::FIXED_DICT) return "/sdcard/settings/userdict_fixed_import_errors.txt";
    if (kind == IME::PREDICT_DICT) return "/sdcard/settings/userpredict_import_errors.txt";
    return "/sdcard/settings/userdict_import_errors.txt";
}

static IME::UserDictKind dictKindFromSelection(int sel) {
    if (sel == 0) return IME::FIXED_DICT;
    if (sel == 1) return IME::DYNAMIC_DICT;
    return IME::PREDICT_DICT;
}

static std::string settingsTrim(const std::string &s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

static void moveCursorLeft(std::string &s, int &cursor) {
    if (cursor <= 0) return;
    cursor--;
    while (cursor > 0 && ((unsigned char)s[cursor] & 0xC0) == 0x80) cursor--;
}

static void moveCursorRight(std::string &s, int &cursor) {
    if (cursor >= (int)s.length()) return;
    cursor++;
    while (cursor < (int)s.length() && ((unsigned char)s[cursor] & 0xC0) == 0x80) cursor++;
}

static void eraseBeforeCursor(std::string &s, int &cursor) {
    if (cursor <= 0) return;
    int prev = cursor - 1;
    while (prev > 0 && ((unsigned char)s[prev] & 0xC0) == 0x80) prev--;
    s.erase(prev, cursor - prev);
    cursor = prev;
}

static void invalidateDictCache() {
    g_settingsState.dictCacheValid = false;
    g_settingsState.dictFilterCacheValid = false;
}

static const std::vector<IME::UserEntryView> &currentDictEntries() {
    if (!g_settingsState.dictCacheValid || g_settingsState.dictCacheKind != g_settingsState.dictKind) {
        g_settingsState.dictEntriesCache = g_ime.userDictEntries(g_settingsState.dictKind);
        g_settingsState.dictCacheKind = g_settingsState.dictKind;
        g_settingsState.dictCacheValid = true;
        g_settingsState.dictFilterCacheValid = false;
    }
    return g_settingsState.dictEntriesCache;
}

static const std::vector<int> &dictFilteredIndices(const std::vector<IME::UserEntryView> &entries);

static void drawDictChoose() {
    ui_clear();
    ui_draw_text_centered(FONT_H, "词库管理", false, true);
    ui_draw_text(8, FONT_H * 3, "固定词库", g_settingsState.dictSelection == 0);
    ui_draw_text(8, FONT_H * 4, "动态词库", g_settingsState.dictSelection == 1);
    ui_draw_text(8, FONT_H * 5, "联想词库", g_settingsState.dictSelection == 2);
    ui_draw_status("Enter进入 Esc返回", "");
    ui_commit();
}

static void drawDictList(bool doCommit = true) {
    auto &entries = currentDictEntries();
    auto &filtered = dictFilteredIndices(entries);
    int total = (int)filtered.size();
    if (g_settingsState.dictSelection >= total) g_settingsState.dictSelection = total - 1;
    if (g_settingsState.dictSelection < 0) g_settingsState.dictSelection = 0;

    ui_clear();
    char title[64];
    snprintf(title, sizeof(title), "%s %d/%d", dictKindLabel(g_settingsState.dictKind),
             (int)entries.size(), dictKindLimit(g_settingsState.dictKind));
    ui_draw_text_centered(FONT_H, title, false, true);

    // 表格底部贴住状态栏分割线:由最后一行单元格底边=STATUS_Y反推表头基线,
    // 空出的顶部余量让表头整体下移,能多放一行就多放一行
    int lastBase = STATUS_Y - FONT_H + g_font.ascent();
    int visible = (lastBase - FONT_H * 2) / FONT_H;
    int startY = lastBase - visible * FONT_H;
    if (visible < 1) visible = 1;
    if (g_settingsState.dictSelection < g_settingsState.dictScroll)
        g_settingsState.dictScroll = g_settingsState.dictSelection;
    if (g_settingsState.dictSelection >= g_settingsState.dictScroll + visible)
        g_settingsState.dictScroll = g_settingsState.dictSelection - visible + 1;

    if (total == 0) {
        ui_draw_text_centered(FONT_H * 4, entries.empty() ? "暂无词条" : "无匹配词条");
    } else {
        u8g2_SetDrawColor(g_u8g2, 0);
        ui_draw_text(8, startY, "  编码", false, true);
        ui_draw_text(120, startY, "候选词", false, true);
        ui_draw_text(320, startY, "频次", false, true);
        for (int i = 0; i < visible && g_settingsState.dictScroll + i < total; i++) {
            int viewIdx = g_settingsState.dictScroll + i;
            int idx = filtered[viewIdx];
            bool sel = viewIdx == g_settingsState.dictSelection;
            bool marked = g_settingsState.dictSelected.count(idx) > 0;
            int rowY = startY + (i + 1) * FONT_H;
            if (rowY >= STATUS_Y) break;
            if (sel) {
                u8g2_SetDrawColor(g_u8g2, 0);
                u8g2_DrawBox(g_u8g2, 0, rowY - g_font.ascent(), SCREEN_W, FONT_H);
                u8g2_SetDrawColor(g_u8g2, 1);
            } else {
                u8g2_SetDrawColor(g_u8g2, 0);
            }
            char mark[2] = { marked ? '*' : ' ', 0 };
            char count[16];
            snprintf(count, sizeof(count), "%d", entries[idx].count);
            g_font.drawText(8, rowY, mark, false);
            g_font.drawText(28, rowY, entries[idx].code.c_str(), false);
            g_font.drawText(120, rowY, entries[idx].word.c_str(), false);
            g_font.drawText(320, rowY, count, false);
            u8g2_SetDrawColor(g_u8g2, 0);
        }
    }
    char left[64];
    if (!g_settingsState.dictNotice.empty()) {
        snprintf(left, sizeof(left), "%s", g_settingsState.dictNotice.c_str());
    } else {
        snprintf(left, sizeof(left), "a加 d删 i导入 e导出 已选%d", (int)g_settingsState.dictSelected.size());
    }
    std::string right = g_settingsState.dictSearchBuffer.empty() ? "Space多选" : ("/" + g_settingsState.dictSearchBuffer);
    if (g_settingsState.dictSearching)
        right += " " + imeStatusLabel(g_settingsState.dictSearchImeActive);
    ui_draw_status(left, right.c_str());
    if (doCommit) ui_commit();
}

static void drawDictSearch() {
    drawDictList(false);
    bool composing = g_settingsState.dictSearchImeActive && g_ime.composing();
    // 上移6px:面板底边不压状态栏分割线(面板高 FONT_H*2+8,原底边超出分割线4px)
    int y = composing ? (STATUS_Y - 67 - FONT_H * 2 - 10) : (STATUS_Y - FONT_H * 2 - 10);
    if (y < FONT_H * 2) y = FONT_H * 2;
    // ui_draw_status 结束时 draw color=1(白),此处必须显式设色:白底黑字
    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, 0, y, SCREEN_W, FONT_H * 2 + 8);
    u8g2_SetDrawColor(g_u8g2, 0);
    ui_draw_text(4, y + FONT_H, "搜索编码或候选词");
    std::string display = g_settingsState.dictSearchBuffer.empty() ? " " : g_settingsState.dictSearchBuffer;
    ui_draw_text(4, y + FONT_H * 2, display.c_str());
    int cx = g_font.textWidth(display.substr(0, g_settingsState.dictSearchCursor).c_str());
    u8g2_DrawBox(g_u8g2, 4 + cx, y + FONT_H * 2 + 4, 8, 3);
    u8g2_SetDrawColor(g_u8g2, 1);
    if (composing) drawIMEUIWithStatusBar();
    ui_commit();
}

static void drawDictAdd() {
    ui_clear();
    char title[64];
    snprintf(title, sizeof(title), "添加%s", dictKindLabel(g_settingsState.dictKind));
    ui_draw_text_centered(FONT_H, title, false, true);
    ui_draw_text(4, FONT_H * 3, g_settingsState.dictKind == IME::PREDICT_DICT ? "格式: 上字 候选" : "格式: code word");
    std::string display = g_settingsState.dictAddBuffer.empty() ? " " : g_settingsState.dictAddBuffer;
    ui_draw_text(4, FONT_H * 4, display.c_str());
    int cx = g_font.textWidth(display.substr(0, g_settingsState.dictAddCursor).c_str());
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawBox(g_u8g2, 4 + cx, FONT_H * 4 + 4, 8, 3);
    u8g2_SetDrawColor(g_u8g2, 1);
    ui_draw_status("Enter确定 Esc取消", imeStatusLabel(g_settingsState.dictAddImeActive).c_str());
    if (g_settingsState.dictAddImeActive && g_ime.composing())
        drawIMEUIWithStatusBar();
    ui_commit();
}

static bool parseDictAdd(const std::string &line, std::string &code, std::string &word) {
    std::string s = settingsTrim(line);
    size_t sp = s.find_first_of(" \t");
    if (sp == std::string::npos) return false;
    code = settingsTrim(s.substr(0, sp));
    std::string rest = settingsTrim(s.substr(sp + 1));
    size_t sp2 = rest.find_first_of(" \t");
    word = settingsTrim(sp2 == std::string::npos ? rest : rest.substr(0, sp2));
    return !code.empty() && !word.empty();
}

static bool parseDictImportLine(const std::string &line, std::string &code,
                                std::string &word, int &count, bool &trad) {
    if (!parseDictAdd(line, code, word)) return false;
    count = 1;
    trad = false;
    std::string s = settingsTrim(line);
    size_t sp1 = s.find_first_of(" \t");
    if (sp1 == std::string::npos) return true;
    std::string rest = settingsTrim(s.substr(sp1 + 1));
    size_t sp2 = rest.find_first_of(" \t");
    if (sp2 == std::string::npos) return true;
    std::string tail = settingsTrim(rest.substr(sp2 + 1));
    size_t sp3 = tail.find_first_of(" \t");
    std::string countText = sp3 == std::string::npos ? tail : tail.substr(0, sp3);
    bool countOk = !countText.empty();
    int parsed = 0;
    for (char c : countText) {
        if (c < '0' || c > '9') { countOk = false; break; }
        parsed = parsed * 10 + (c - '0');
    }
    if (countOk && parsed > 0) count = parsed;
    if (sp3 != std::string::npos) {
        std::string flag = settingsTrim(tail.substr(sp3 + 1));
        trad = flag == "1" || flag == "t" || flag == "T";
    }
    return true;
}

struct DictImportResult {
    bool opened = false;
    int imported = 0;
    int skipped = 0;
    int malformed = 0;
};

static std::string dictImportSummary(const DictImportResult &r) {
    if (!r.opened) return "未找到导入文件";
    char buf[64];
    snprintf(buf, sizeof(buf), "导入%d 跳过%d 错%d", r.imported, r.skipped, r.malformed);
    return buf;
}

static bool exportCurrentDict() {
    auto &entries = currentDictEntries();
    const char *path = dictExportPath(g_settingsState.dictKind);
    mkdir("/sdcard/settings", 0777);
    FILE *f = fopen(path, "w");
    if (!f) return false;
    for (auto &e : entries) {
        std::string line = e.code + " " + e.word + " " + std::to_string(e.count)
                         + (e.trad ? " 1" : "") + "\n";
        fwrite(line.data(), 1, line.size(), f);
    }
    return fclose(f) == 0;
}

static DictImportResult importCurrentDict() {
    DictImportResult result;
    const char *path = dictImportPath(g_settingsState.dictKind);
    FILE *f = fopen(path, "r");
    if (!f) return result;
    result.opened = true;
    std::vector<IME::UserEntryView> parsedEntries;
    std::vector<std::string> badLines;
    char buf[256];
    while (fgets(buf, sizeof(buf), f)) {
        std::string raw = settingsTrim(buf);
        if (raw.empty() || raw[0] == '#') continue;
        std::string code, word;
        int count = 1;
        bool trad = false;
        if (!parseDictImportLine(buf, code, word, count, trad)) {
            result.malformed++;
            badLines.push_back(raw);
            continue;
        }
        parsedEntries.push_back({code, word, count, trad});
    }
    fclose(f);
    const char *errPath = dictImportErrorPath(g_settingsState.dictKind);
    if (badLines.empty()) {
        remove(errPath);
    } else {
        FILE *ef = fopen(errPath, "w");
        if (ef) {
            for (auto &line : badLines) {
                fwrite(line.data(), 1, line.size(), ef);
                fwrite("\n", 1, 1, ef);
            }
            fclose(ef);
        }
    }
    int skipped = 0;
    result.imported = g_ime.addUserDictEntries(g_settingsState.dictKind, parsedEntries, &skipped);
    result.skipped = skipped;
    return result;
}

static const std::vector<int> &dictFilteredIndices(const std::vector<IME::UserEntryView> &entries) {
    std::string q = settingsTrim(g_settingsState.dictSearchBuffer);
    if (g_settingsState.dictFilterCacheValid &&
        g_settingsState.dictFilterCacheQuery == q &&
        g_settingsState.dictFilteredCache.size() <= entries.size())
        return g_settingsState.dictFilteredCache;
    g_settingsState.dictFilteredCache.clear();
    g_settingsState.dictFilteredCache.reserve(entries.size());
    for (int i = 0; i < (int)entries.size(); i++) {
        if (q.empty() || entries[i].code.find(q) != std::string::npos ||
            entries[i].word.find(q) != std::string::npos)
            g_settingsState.dictFilteredCache.push_back(i);
    }
    g_settingsState.dictFilterCacheQuery = q;
    g_settingsState.dictFilterCacheValid = true;
    return g_settingsState.dictFilteredCache;
}

// ── 日记模板：选择浮层与 Markdown 预览 ──────────────────────────────────
static void drawSettingsBrowse(bool doCommit = true);

// 按像素宽度截断 UTF-8 文本，末尾补省略号。
static std::string fitTextWidth(const std::string &text, int maxW) {
    if (g_font.textWidth(text.c_str()) <= maxW) return text;
    std::string out = text;
    while (!out.empty()) {
        size_t i = out.size() - 1;
        while (i > 0 && ((unsigned char)out[i] & 0xC0) == 0x80) i--;
        out.erase(i);
        if (g_font.textWidth((out + "…").c_str()) <= maxW) return out + "…";
    }
    return "";
}

static void refreshTemplateEntries() {
    auto &st = g_settingsState;
    st.tplEntries = journalTemplateList();
    st.tplScroll = 0;
    // 浮层第 0 行固定是「无」（关闭模板日记），文件从第 1 行开始。
    int sel = 0;
    if (journalTemplateEnabled() && !st.tplEntries.empty()) {
        sel = 1;  // 从未显式选择时，生效的是列表第一个模板
        std::string selected = journalTemplateSelected();
        for (int i = 0; i < (int)st.tplEntries.size(); i++) {
            if (st.tplEntries[i] == selected) {
                sel = i + 1;
                break;
            }
        }
    }
    st.tplSelection = sel;
}

// 浮动菜单画在已经绘制好的设置页上，由调用方最后 ui_commit。
static void drawTemplateListPopup() {
    auto &st = g_settingsState;
    const int fileCount = (int)st.tplEntries.size();
    const int total = fileCount + 1;  // 第 0 行是「无」
    const int rowH = FONT_H + 2;
    int visible = std::min(total, 7);
    if (visible < 1) visible = 1;

    if (st.tplSelection >= total) st.tplSelection = total - 1;
    if (st.tplSelection < 0) st.tplSelection = 0;
    if (st.tplSelection < st.tplScroll) st.tplScroll = st.tplSelection;
    if (st.tplSelection >= st.tplScroll + visible)
        st.tplScroll = st.tplSelection - visible + 1;
    if (st.tplScroll < 0) st.tplScroll = 0;

    const int pad = 8;
    const int panelW = SCREEN_W - 24;
    const int hintRows = fileCount == 0 ? 1 : 0;
    const int panelH = pad + FONT_H + 6 + visible * rowH + hintRows * rowH + pad;
    const int px = (SCREEN_W - panelW) / 2;
    const int py = (SCREEN_H - panelH) / 2;

    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, px, py, panelW, panelH);
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawFrame(g_u8g2, px, py, panelW, panelH);

    char title[48];
    snprintf(title, sizeof(title), "选择日记模板  %d", fileCount);
    int ty = py + pad + g_font.ascent();
    g_font.drawText(px + (panelW - g_font.textWidth(title)) / 2, ty, title, false);
    int sepY = ty + g_font.descent() + 3;
    u8g2_DrawHLine(g_u8g2, px + 8, sepY, panelW - 16);

    for (int i = 0; i < visible && st.tplScroll + i < total; i++) {
        int idx = st.tplScroll + i;
        int baseline = sepY + 6 + g_font.ascent() + i * rowH;
        bool sel = idx == st.tplSelection;
        if (sel) {
            u8g2_SetDrawColor(g_u8g2, 0);
            u8g2_DrawBox(g_u8g2, px + 4, baseline - g_font.ascent() - 1,
                         panelW - 8, rowH);
            u8g2_SetDrawColor(g_u8g2, 1);
        } else {
            u8g2_SetDrawColor(g_u8g2, 0);
        }
        std::string name = (idx == 0)
            ? std::string("无（关闭模板日记）")
            : journalTemplateDisplayName(st.tplEntries[idx - 1]);
        name = fitTextWidth(name, panelW - 24);
        g_font.drawText(px + 12, baseline, name.c_str(), false);
    }
    if (fileCount == 0) {
        const char *empty = "Templates目录下没有 .md 模板";
        int ey = sepY + 6 + g_font.ascent() + visible * rowH;
        g_font.drawText(px + (panelW - g_font.textWidth(empty)) / 2, ey, empty, false);
    }
    u8g2_SetDrawColor(g_u8g2, 0);
}

static void splitTemplateLines(const std::string &text, std::vector<std::string> &lines) {
    lines.clear();
    size_t pos = 0;
    while (pos < text.length()) {
        size_t nl = text.find('\n', pos);
        lines.push_back(nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    if (lines.empty()) lines.push_back("");
}

// 读取当前模板并准备好预览用的折行/Markdown 缓存。
static bool prepareTemplatePreview(std::string &error) {
    std::string content;
    if (!journalTemplateLoadSelected(content, error)) return false;
    auto &st = g_settingsState;
    st.tplPreviewName = journalTemplateDisplayName(journalTemplateSelected());
    splitTemplateLines(content, st.tplPreviewLines);
    st.tplPreviewMd = mdClassifyLines(st.tplPreviewLines);
    st.tplPreviewVrows = buildVrows(st.tplPreviewLines, &st.tplPreviewMd, nullptr);
    st.tplPreviewScroll = 0;
    return true;
}

static void drawTemplatePreview() {
    auto &st = g_settingsState;
    const int headerY = FONT_H;
    const int sepY = headerY + g_font.descent();
    const int contentY = sepY + 26;
    const int contentMaxY = STATUS_Y;
    const int viewH = contentMaxY - contentY;

    mdSetRenderEnabled(true);
    int maxScroll = st.tplPreviewVrows.empty() ? 0 :
        vrowScrollToShow(st.tplPreviewVrows, (int)st.tplPreviewVrows.size() - 1,
                         viewH, &st.tplPreviewMd);
    if (maxScroll < 0) maxScroll = 0;
    if (st.tplPreviewScroll > maxScroll) st.tplPreviewScroll = maxScroll;
    if (st.tplPreviewScroll < 0) st.tplPreviewScroll = 0;

    ui_clear();
    ui_draw_text(4, headerY, "模板预览", true);
    int nameW = g_font.textWidth(st.tplPreviewName.c_str());
    if (4 + g_font.textWidth("模板预览") + 8 <= SCREEN_W - nameW - 4)
        ui_draw_text(SCREEN_W - nameW - 4, headerY, st.tplPreviewName.c_str());
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawHLine(g_u8g2, 4, sepY, SCREEN_W - 8);

    int ly = contentY;
    for (int idx = st.tplPreviewScroll; idx < (int)st.tplPreviewVrows.size(); idx++) {
        if (idx > st.tplPreviewScroll) {
            ly += textLineSpacing() + vrowGapBefore(st.tplPreviewVrows, idx, &st.tplPreviewMd);
            if (ly + g_font.descent() > contentMaxY) break;
        }
        auto &vr = st.tplPreviewVrows[idx];
        mdDrawVrow(4, ly, st.tplPreviewLines[vr.lineIdx], vr.start, vr.end,
                   st.tplPreviewMd[vr.lineIdx], vr.indentCells);
    }

    if (st.tplPreviewScroll > 0 && maxScroll > 0) {
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", st.tplPreviewScroll * 100 / maxScroll);
        ui_draw_text(SCREEN_W - g_font.textWidth(pct) - 4, headerY, pct);
    }
    ui_draw_status("↑↓滚动 Esc返回", "");
    ui_commit();
}

static bool connect_wifi_from_settings() {
    std::string ssid = g_settings.wifiSsid();
    if (ssid.empty()) return false;
    std::string pass = g_settings.wifiPassword();
    g_wifi.begin();
    return g_wifi.connect(ssid.c_str(), pass.c_str());
}

// ── WiFi 扫描连接 ────────────────────────────────────────────────────────
// esp_wifi_scan_start(block=true) 会占住调用者最长约 4 秒, 所以放到后台
// 任务里跑; 主循环只在 SETTINGS_WIFI_LIST 模式下轮询结果并重绘浮层。
// 与天气/润色面板同一套做法, 界面不会卡死。
static std::mutex s_wifiScanMutex;
static std::vector<WifiScanEntry> s_wifiScanResult;
static volatile bool s_wifiScanDone = false;
static volatile bool s_wifiScanOk = false;
// 每次启动扫描加一。旧任务(比如关闭浮层后又重开)晚到时结果作废, 避免
// 上一次扫描覆盖这一次的列表。
static volatile uint32_t s_wifiScanGen = 0;

static void wifiScanTask(void *arg) {
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    {
        // 所有带析构的局部量都必须在这个作用域里结束: vTaskDelete 直接消失,
        // 不会展开栈, 留在栈上的 vector/string 会永久泄漏。
        std::vector<WifiScanEntry> out;
        bool ok = g_wifi.scanNetworks(out);
        {
            std::lock_guard<std::mutex> lock(s_wifiScanMutex);
            // 更晚的扫描已经启动时这一批结果作废。也不能在持锁时
            // vTaskDelete: lock_guard 不会析构, 互斥锁会永远锁住。
            if (gen == s_wifiScanGen) {
                s_wifiScanResult.swap(out);
                s_wifiScanOk = ok;
                s_wifiScanDone = true;
            }
        }
        std::vector<WifiScanEntry>().swap(out);  // 作废分支的内存立即归还
    }
    vTaskDelete(nullptr);
}

static void wifiScanStart() {
    auto &st = g_settingsState;
    st.wifiScanRunning = true;
    st.wifiScanFailed = false;
    uint32_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(s_wifiScanMutex);
        std::vector<WifiScanEntry>().swap(s_wifiScanResult);
        s_wifiScanGen = s_wifiScanGen + 1;
        gen = s_wifiScanGen;
        s_wifiScanDone = false;
    }
    // 任务栈要放下 scanNetworks 里 32 条 wifi_ap_record_t(约 3.5KB)的临时
    // 数组, 4KB 会溢出。
    if (xTaskCreate(wifiScanTask, "wifiscan", 8192,
                    (void *)(uintptr_t)gen, 1, nullptr) != pdPASS) {
        st.wifiScanRunning = false;
        st.wifiScanFailed = true;
    }
}

// 把后台结果搬进界面状态: 按信号从强到弱排序, 同一 SSID(多 BSSID mesh)
// 只保留最强的一条。
static void wifiTakeScanResult() {
    auto &st = g_settingsState;
    std::vector<WifiScanEntry> entries;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(s_wifiScanMutex);
        entries.swap(s_wifiScanResult);
        ok = s_wifiScanOk;
    }
    std::sort(entries.begin(), entries.end(),
              [](const WifiScanEntry &a, const WifiScanEntry &b) { return a.rssi > b.rssi; });
    std::vector<WifiScanEntry>().swap(st.wifiEntries);
    st.wifiEntries.reserve(entries.size());
    for (auto &e : entries) {
        bool dup = false;
        for (auto &d : st.wifiEntries) {
            if (d.ssid == e.ssid) { dup = true; break; }
        }
        if (!dup) st.wifiEntries.push_back(std::move(e));
    }
    st.wifiScanFailed = !ok;
    st.wifiSelection = 0;
    st.wifiScroll = 0;
}

static void wifiPollScan() {
    auto &st = g_settingsState;
    if (st.wifiScanRunning && s_wifiScanDone) {
        st.wifiScanRunning = false;
        wifiTakeScanResult();
    }
}

static void wifiDialogOpen() {
    auto &st = g_settingsState;
    st.wifiWasConnected = g_wifi.isConnected();
    std::vector<WifiScanEntry>().swap(st.wifiEntries);
    st.wifiSelection = 0;
    st.wifiScroll = 0;
    st.wifiPendingSsid.clear();
    st.wifiPendingOpen = false;
    st.wifiPassBuffer.clear();
    st.wifiPassCursor = 0;
    st.mode = SETTINGS_WIFI_LIST;
    wifiScanStart();
}

static void wifiDialogClose() {
    auto &st = g_settingsState;
    st.mode = SETTINGS_BROWSE;
    std::vector<WifiScanEntry>().swap(st.wifiEntries);
    // 扫描期间扫描任务还持有 WiFi 锁, 此时不能调 disconnect()(会阻塞到
    // 扫描结束); scanNetworks 结束时会自己关掉本次打开的射频。
    if (!st.wifiScanRunning && !st.wifiWasConnected && !g_wifi.isConnected())
        g_wifi.disconnect();
}

// 保存 SSID/密码并立即验证连接。验证完按 app 的按需用网策略恢复:
// 进浮层前没联网的话, 试连完就把射频关掉, 免得一直在线拖住自动休眠。
static bool wifiSaveAndTest(const std::string &ssid, const std::string &pass, bool open) {
    g_settings.setString("wifi_ssid", ssid);
    g_settings.setString("wifi_pass", pass);
    ui_clear();
    ui_show_message_centered("正在连接WiFi...");
    ui_commit();
    bool ok = g_wifi.begin() && g_wifi.connect(ssid.c_str(), pass.c_str(), open);
    // 失败时 connect() 会把驱动留在"自动重连新 SSID"状态: 密码错就永远重试,
    // 白白耗电(旧连接也已被新配置顶掉); 所以失败一定关射频。成功但进浮层前
    // 本来没联网的, 同样按按需策略关掉, 免得拖住自动休眠。
    if (!ok || !g_settingsState.wifiWasConnected) g_wifi.disconnect();
    return ok;
}

// 浮层画在已绘制的设置页上, 由调用方 ui_commit。
static void drawWifiListPopup() {
    auto &st = g_settingsState;
    const int rowH = FONT_H + 2;
    const int pad = 8;
    const int panelW = SCREEN_W - 24;
    const int total = (int)st.wifiEntries.size();
    const int maxVisible = 7;  // 与模板选择浮层同高, 不压到状态栏

    int lines = 1;
    if (!st.wifiScanRunning && !st.wifiScanFailed && total > 0)
        lines = std::min(total, maxVisible);
    const int panelH = pad + FONT_H + 6 + lines * rowH + pad;
    const int px = (SCREEN_W - panelW) / 2;
    const int py = (SCREEN_H - panelH) / 2;

    // 浮层数据可能在扫描完成后变多/变少, 每次绘制都把选择夹回范围。
    if (st.wifiSelection < 0) st.wifiSelection = 0;
    if (total > 0 && st.wifiSelection >= total) st.wifiSelection = total - 1;
    if (st.wifiSelection < st.wifiScroll) st.wifiScroll = st.wifiSelection;
    if (st.wifiSelection >= st.wifiScroll + lines) st.wifiScroll = st.wifiSelection - lines + 1;
    if (st.wifiScroll < 0) st.wifiScroll = 0;

    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, px, py, panelW, panelH);
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawFrame(g_u8g2, px, py, panelW, panelH);

    g_font.drawText(px + 12, py + pad + g_font.ascent(), "WiFi 网络", false);
    char info[32];
    if (st.wifiScanRunning) snprintf(info, sizeof(info), "扫描中");
    else if (st.wifiScanFailed) snprintf(info, sizeof(info), "失败");
    else snprintf(info, sizeof(info), "%d 个", total);
    g_font.drawText(px + panelW - 12 - g_font.textWidth(info),
                    py + pad + g_font.ascent(), info, false);
    int sepY = py + pad + g_font.ascent() + g_font.descent() + 3;
    u8g2_DrawHLine(g_u8g2, px + 8, sepY, panelW - 16);

    const int textTop = sepY + 6;
    if (st.wifiScanRunning) {
        g_font.drawText(px + 12, textTop + g_font.ascent(), "正在扫描附近WiFi...", false);
    } else if (st.wifiScanFailed) {
        g_font.drawText(px + 12, textTop + g_font.ascent(), "扫描失败, 按R重试", false);
    } else if (total == 0) {
        g_font.drawText(px + 12, textTop + g_font.ascent(), "未发现WiFi网络", false);
    } else {
        for (int i = 0; i < lines && st.wifiScroll + i < total; i++) {
            const int idx = st.wifiScroll + i;
            const int baseline = textTop + g_font.ascent() + i * rowH;
            const bool sel = idx == st.wifiSelection;
            if (sel) {
                u8g2_SetDrawColor(g_u8g2, 0);
                u8g2_DrawBox(g_u8g2, px + 4, baseline - g_font.ascent() - 1,
                             panelW - 8, rowH);
                u8g2_SetDrawColor(g_u8g2, 1);
            } else {
                u8g2_SetDrawColor(g_u8g2, 0);
            }
            const WifiScanEntry &e = st.wifiEntries[idx];
            const char *tag = (e.ssid == g_settings.wifiSsid()) ? "当前"
                              : (e.open ? "开放" : "加密");
            const int tagW = g_font.textWidth(tag);
            std::string name = fitTextWidth(e.ssid, panelW - 24 - tagW - 8);
            g_font.drawText(px + 12, baseline, name.c_str(), false);
            g_font.drawText(px + panelW - 12 - tagW, baseline, tag, false);
        }
    }
    u8g2_SetDrawColor(g_u8g2, 0);
}

static void drawWifiPassPopup() {
    auto &st = g_settingsState;
    const int pad = 10;
    const int panelW = SCREEN_W - 32;
    const int panelH = pad * 2 + FONT_H + 6 + 2 * (FONT_H + 6);
    const int px = (SCREEN_W - panelW) / 2;
    const int py = (SCREEN_H - panelH) / 2;

    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, px, py, panelW, panelH);
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawFrame(g_u8g2, px, py, panelW, panelH);

    g_font.drawText(px + 12, py + pad + g_font.ascent(), "输入WiFi密码", false);
    int sepY = py + pad + g_font.ascent() + g_font.descent() + 3;
    u8g2_DrawHLine(g_u8g2, px + 8, sepY, panelW - 16);

    int y = sepY + 6 + g_font.ascent();
    std::string ssid = fitTextWidth(st.wifiPendingSsid, panelW - 24);
    g_font.drawText(px + 12, y, ssid.c_str(), false);
    y += FONT_H + 6;

    std::string display(st.wifiPassBuffer.size(), '*');
    if (display.empty()) display = " ";
    g_font.drawText(px + 12, y, display.c_str(), false);
    int cx = g_font.textWidth(display.substr(0, st.wifiPassCursor).c_str());
    u8g2_DrawBox(g_u8g2, px + 12 + cx, y + 4, 8, 3);
    u8g2_SetDrawColor(g_u8g2, 1);
}

// ── Screen entry points ──────────────────────────────────────────────────
void screen_settings_init() {
    g_settingsState.selection = g_settingsState.scroll = 0;
    for (int i = 0; i < SG_COUNT; i++) s_groupExpanded[i] = false;
    g_settingsState.editing = false;
    g_settingsState.editField = -1;
    g_settingsState.editBuffer.clear();
    g_settingsState.editCursor = 0;
    g_settingsState.imeActive = false;
    g_settingsState.mode = SETTINGS_BROWSE;
    g_settingsState.dictKind = IME::FIXED_DICT;
    g_settingsState.dictSelection = 0;
    g_settingsState.dictScroll = 0;
    g_settingsState.dictSelected.clear();
    g_settingsState.dictAddBuffer.clear();
    g_settingsState.dictAddCursor = 0;
    g_settingsState.dictAddImeActive = false;
    g_settingsState.dictSearching = false;
    g_settingsState.dictSearchBuffer.clear();
    g_settingsState.dictSearchCursor = 0;
    g_settingsState.dictSearchImeActive = false;
    g_settingsState.dictNotice.clear();
    g_settingsState.tplEntries.clear();
    g_settingsState.tplSelection = 0;
    g_settingsState.tplScroll = 0;
    g_settingsState.tplPreviewName.clear();
    g_settingsState.tplPreviewLines.clear();
    g_settingsState.tplPreviewMd.clear();
    g_settingsState.tplPreviewVrows.clear();
    g_settingsState.tplPreviewScroll = 0;
    // WiFi 扫描浮层: 退出设置时可能还有扫描任务在跑, 它的结果只会落在
    // 静态缓冲里, 这里把界面状态清干净即可。
    g_settingsState.wifiScanRunning = false;
    g_settingsState.wifiScanFailed = false;
    g_settingsState.wifiWasConnected = false;
    g_settingsState.wifiSelection = 0;
    g_settingsState.wifiScroll = 0;
    g_settingsState.wifiPendingSsid.clear();
    g_settingsState.wifiPendingOpen = false;
    g_settingsState.wifiPassBuffer.clear();
    g_settingsState.wifiPassCursor = 0;
    std::vector<WifiScanEntry>().swap(g_settingsState.wifiEntries);
    {
        std::lock_guard<std::mutex> lock(s_wifiScanMutex);
        std::vector<WifiScanEntry>().swap(s_wifiScanResult);
        // 世代 +1: 退出设置时可能还有扫描任务在跑, 它晚到的结果直接作废,
        // 不再往静态缓冲里写。
        s_wifiScanGen = s_wifiScanGen + 1;
        s_wifiScanDone = false;
    }
    invalidateDictCache();
}

AppState screen_settings_handle(int key, ScreenContext &ctx) {
    // ── Template selection popup (floating over the settings page) ────
    if (g_settingsState.mode == SETTINGS_TPL_LIST) {
        const int total = (int)g_settingsState.tplEntries.size() + 1;  // 含「无」
        if (key == 0x1B || key == 'q' || key == 'Q') {
            g_settingsState.mode = SETTINGS_BROWSE;
        } else if (key == KEY_UP || key == 'k') {
            if (g_settingsState.tplSelection > 0) g_settingsState.tplSelection--;
        } else if (key == KEY_DOWN || key == 'j') {
            if (g_settingsState.tplSelection < total - 1) g_settingsState.tplSelection++;
        } else if (key == KEY_PAGE_UP) {
            g_settingsState.tplSelection = std::max(0, g_settingsState.tplSelection - 7);
        } else if (key == KEY_PAGE_DOWN) {
            g_settingsState.tplSelection = std::min(total - 1, g_settingsState.tplSelection + 7);
        } else if (key == 0x0A || key == 0x0D) {
            if (g_settingsState.tplSelection == 0)
                journalTemplateSelectNone();
            else
                journalTemplateSelect(g_settingsState.tplEntries[g_settingsState.tplSelection - 1]);
            g_settingsState.mode = SETTINGS_BROWSE;
        }
        drawSettingsBrowse(false);
        if (g_settingsState.mode == SETTINGS_TPL_LIST) {
            drawTemplateListPopup();
            ui_draw_status("↑↓选择 Enter确定 Esc取消", "");
        }
        ui_commit();
        return APP_SETTINGS;
    }

    // ── Template Markdown preview ─────────────────────────────────────
    if (g_settingsState.mode == SETTINGS_TPL_PREVIEW) {
        auto &st = g_settingsState;
        if (key == 0x1B || key == 'q' || key == 'Q') {
            st.mode = SETTINGS_BROWSE;
            drawSettingsBrowse();
            return APP_SETTINGS;
        }
        const int viewH = STATUS_Y - (FONT_H + g_font.descent() + 26);
        int maxScroll = st.tplPreviewVrows.empty() ? 0 :
            vrowScrollToShow(st.tplPreviewVrows, (int)st.tplPreviewVrows.size() - 1,
                             viewH, &st.tplPreviewMd);
        if (maxScroll < 0) maxScroll = 0;
        if (key == 'j' || key == KEY_DOWN) st.tplPreviewScroll++;
        if (key == 'k' || key == KEY_UP) st.tplPreviewScroll--;
        if (key == KEY_PAGE_DOWN) st.tplPreviewScroll += 10;
        if (key == KEY_PAGE_UP) st.tplPreviewScroll -= 10;
        if (st.tplPreviewScroll < 0) st.tplPreviewScroll = 0;
        if (st.tplPreviewScroll > maxScroll) st.tplPreviewScroll = maxScroll;
        drawTemplatePreview();
        return APP_SETTINGS;
    }

    // ── WiFi 扫描结果浮层 ─────────────────────────────────────────────
    if (g_settingsState.mode == SETTINGS_WIFI_LIST) {
        auto &st = g_settingsState;
        wifiPollScan();  // key==0 的空闲节拍也走这里, 扫描一结束就刷新
        const int total = (int)st.wifiEntries.size();

        if (key == 0x1B || key == 'q' || key == 'Q') {
            wifiDialogClose();
        } else if ((key == 'r' || key == 'R') && !st.wifiScanRunning) {
            wifiScanStart();
        } else if (key == KEY_UP || key == 'k') {
            if (st.wifiSelection > 0) st.wifiSelection--;
        } else if (key == KEY_DOWN || key == 'j') {
            if (st.wifiSelection + 1 < total) st.wifiSelection++;
        } else if (key == KEY_PAGE_UP) {
            st.wifiSelection = std::max(0, st.wifiSelection - 7);
        } else if (key == KEY_PAGE_DOWN) {
            if (total > 0) st.wifiSelection = std::min(total - 1, st.wifiSelection + 7);
        } else if ((key == 0x0A || key == 0x0D) && !st.wifiScanRunning && total > 0) {
            if (st.wifiSelection >= total) st.wifiSelection = total - 1;  // 防御性夹取
            const WifiScanEntry &e = st.wifiEntries[st.wifiSelection];
            st.wifiPendingSsid = e.ssid;
            st.wifiPendingOpen = e.open;
            if (e.open) {
                // 开放网络不需要密码, 直接保存并试连
                bool ok = wifiSaveAndTest(e.ssid, "", true);
                ui_clear();
                ui_show_message_centered(ok ? "已保存，连接测试成功" : "连接失败，请重试");
                ui_commit();
                vTaskDelay(pdMS_TO_TICKS(ok ? 1200 : 1800));
                wifiDialogClose();
            } else {
                st.wifiPassBuffer = (e.ssid == g_settings.wifiSsid())
                                        ? g_settings.wifiPassword()
                                        : std::string();
                st.wifiPassCursor = (int)st.wifiPassBuffer.size();
                st.mode = SETTINGS_WIFI_PASS;
            }
        }

        if (st.mode == SETTINGS_WIFI_LIST) {
            drawSettingsBrowse(false);
            drawWifiListPopup();
            const char *hint = st.wifiScanRunning ? "正在扫描附近WiFi..."
                               : st.wifiScanFailed ? "扫描失败 R重试 Esc退出"
                               : total == 0 ? "未发现网络 R重扫 Esc退出"
                                            : "↑↓选择 Enter连接 R重扫 Esc退出";
            ui_draw_status(hint, "");
            ui_commit();
            return APP_SETTINGS;
        }
        if (st.mode == SETTINGS_WIFI_PASS) {
            drawSettingsBrowse(false);
            drawWifiPassPopup();
            ui_draw_status("Enter连接 Esc返回", "");
            ui_commit();
            return APP_SETTINGS;
        }
        // Esc / 开放网络试连结束: 浮层已关闭
        drawSettingsBrowse();
        return APP_SETTINGS;
    }

    // ── WiFi 密码输入浮层 ─────────────────────────────────────────────
    if (g_settingsState.mode == SETTINGS_WIFI_PASS) {
        auto &st = g_settingsState;

        if (key == 0x1B) {
            // 返回列表, 丢弃已输入的密码
            st.wifiPassBuffer.clear();
            st.wifiPassCursor = 0;
            st.mode = SETTINGS_WIFI_LIST;
        } else if (key == KEY_LEFT) {
            moveCursorLeft(st.wifiPassBuffer, st.wifiPassCursor);
        } else if (key == KEY_RIGHT) {
            moveCursorRight(st.wifiPassBuffer, st.wifiPassCursor);
        } else if (key == KEY_HOME) {
            st.wifiPassCursor = 0;
        } else if (key == KEY_END) {
            st.wifiPassCursor = (int)st.wifiPassBuffer.size();
        } else if (key == 0x7F || key == 0x08) {
            eraseBeforeCursor(st.wifiPassBuffer, st.wifiPassCursor);
        } else if (key == 0x0A || key == 0x0D) {
            bool ok = wifiSaveAndTest(st.wifiPendingSsid, st.wifiPassBuffer,
                                      st.wifiPendingOpen);
            ui_clear();
            ui_show_message_centered(ok ? "已保存，连接测试成功" : "连接失败，请检查密码");
            ui_commit();
            vTaskDelay(pdMS_TO_TICKS(ok ? 1200 : 1800));
            if (ok) {
                wifiDialogClose();
            } else {
                // 留在密码框里, 保留已输入内容方便修改
                drawSettingsBrowse(false);
                drawWifiPassPopup();
                ui_draw_status("Enter重试 Esc返回", "");
                ui_commit();
                return APP_SETTINGS;
            }
        } else if (key >= 0x20 && key <= 0x7E) {
            // WiFi 密码是 ASCII 口令, 最多 63 字节(WPA2 上限)
            if (st.wifiPassBuffer.size() < 63) {
                st.wifiPassBuffer.insert(st.wifiPassCursor, 1, (char)key);
                st.wifiPassCursor++;
            }
        }

        if (st.mode == SETTINGS_WIFI_PASS) {
            drawSettingsBrowse(false);
            drawWifiPassPopup();
            ui_draw_status("Enter连接 Esc返回", "");
            ui_commit();
            return APP_SETTINGS;
        }
        if (st.mode == SETTINGS_WIFI_LIST) {
            // Esc → 回到扫描列表(保留已有结果, 不重新扫描)
            drawSettingsBrowse(false);
            drawWifiListPopup();
            ui_draw_status("↑↓选择 Enter连接 R重扫 Esc退出", "");
            ui_commit();
        } else {
            // 连接成功, 浮层已关闭
            drawSettingsBrowse();
        }
        return APP_SETTINGS;
    }

    // ── User dictionary manager ───────────────────────────────────────
    if (g_settingsState.mode == SETTINGS_DICT_CHOOSE) {
        if (key == 0x1B || key == 'q' || key == 'Q') {
            g_settingsState.mode = SETTINGS_BROWSE;
        } else if (key == KEY_UP || key == 'k') {
            g_settingsState.dictSelection = (g_settingsState.dictSelection + 2) % 3;
        } else if (key == KEY_DOWN || key == 'j') {
            g_settingsState.dictSelection = (g_settingsState.dictSelection + 1) % 3;
        } else if (key == 0x0A || key == 0x0D) {
            g_settingsState.dictKind = dictKindFromSelection(g_settingsState.dictSelection);
            invalidateDictCache();
            g_settingsState.dictSelection = 0;
            g_settingsState.dictScroll = 0;
            g_settingsState.dictSelected.clear();
            g_settingsState.dictSearchBuffer.clear();
            g_settingsState.dictSearchCursor = 0;
            g_settingsState.mode = SETTINGS_DICT_LIST;
        }
        drawDictChoose();
        return APP_SETTINGS;
    }

    if (g_settingsState.mode == SETTINGS_DICT_LIST && g_settingsState.dictSearching) {
        if (g_settingsState.dictSearchImeActive && key != 0) {
            std::string imeOut;
            if (g_ime.handleKey(key, imeOut)) {
                if (!imeOut.empty()) {
                    g_settingsState.dictSearchBuffer.insert(g_settingsState.dictSearchCursor, imeOut);
                    g_settingsState.dictSearchCursor += (int)imeOut.length();
                    g_settingsState.dictFilterCacheValid = false;
                }
                drawDictSearch();
                return APP_SETTINGS;
            }
        }
        if (key == KEY_IME_TOGGLE) {
            g_settingsState.dictSearchImeActive = !g_settingsState.dictSearchImeActive;
            g_ime.setActive(g_settingsState.dictSearchImeActive);
        } else if (key == 0x1B) {
            g_settingsState.dictSearching = false;
            g_settingsState.dictSearchImeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x0A || key == 0x0D) {
            g_settingsState.dictSearching = false;
            g_settingsState.dictSelection = 0;
            g_settingsState.dictScroll = 0;
            g_settingsState.dictSearchImeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x7F || key == 0x08) {
            eraseBeforeCursor(g_settingsState.dictSearchBuffer, g_settingsState.dictSearchCursor);
            g_settingsState.dictSelection = 0;
            g_settingsState.dictScroll = 0;
            g_settingsState.dictFilterCacheValid = false;
        } else if (key == KEY_LEFT) {
            moveCursorLeft(g_settingsState.dictSearchBuffer, g_settingsState.dictSearchCursor);
        } else if (key == KEY_RIGHT) {
            moveCursorRight(g_settingsState.dictSearchBuffer, g_settingsState.dictSearchCursor);
        } else if (key >= 0x20 && key <= 0x7E) {
            g_settingsState.dictSearchBuffer.insert(g_settingsState.dictSearchCursor, 1, (char)key);
            g_settingsState.dictSearchCursor++;
            g_settingsState.dictSelection = 0;
            g_settingsState.dictScroll = 0;
            g_settingsState.dictFilterCacheValid = false;
        }
        drawDictSearch();
        return APP_SETTINGS;
    }

    if (g_settingsState.mode == SETTINGS_DICT_LIST) {
        auto &entries = currentDictEntries();
        auto &filtered = dictFilteredIndices(entries);
        int total = (int)filtered.size();
        if (key == 0x1B || key == 'q' || key == 'Q') {
            g_settingsState.mode = SETTINGS_DICT_CHOOSE;
            g_settingsState.dictSelected.clear();
            g_settingsState.dictSearchBuffer.clear();
            g_settingsState.dictNotice.clear();
        } else if (key == KEY_UP || key == 'k') {
            if (g_settingsState.dictSelection > 0) g_settingsState.dictSelection--;
        } else if (key == KEY_DOWN || key == 'j') {
            if (g_settingsState.dictSelection < total - 1) g_settingsState.dictSelection++;
        } else if (key == '/') {
            g_settingsState.dictSearching = true;
            g_settingsState.dictSearchCursor = (int)g_settingsState.dictSearchBuffer.length();
            g_settingsState.dictSearchImeActive = false;
            g_settingsState.dictNotice.clear();
        } else if (key == 'a' || key == 'A') {
            g_settingsState.mode = SETTINGS_DICT_ADD;
            g_settingsState.dictAddBuffer.clear();
            g_settingsState.dictAddCursor = 0;
            g_settingsState.dictAddImeActive = false;
            g_ime.setActive(false);
            g_settingsState.dictNotice.clear();
        } else if (key == ' ' && total > 0) {
            int realIdx = filtered[g_settingsState.dictSelection];
            if (g_settingsState.dictSelected.count(realIdx)) g_settingsState.dictSelected.erase(realIdx);
            else g_settingsState.dictSelected.insert(realIdx);
            g_settingsState.dictNotice.clear();
        } else if ((key == 'd' || key == 'D') && total > 0) {
            std::vector<int> indices;
            if (g_settingsState.dictSelected.empty()) {
                indices.push_back(filtered[g_settingsState.dictSelection]);
            } else {
                for (int idx : g_settingsState.dictSelected) indices.push_back(idx);
            }
            g_ime.removeUserDictEntries(g_settingsState.dictKind, indices);
            invalidateDictCache();
            g_settingsState.dictSelected.clear();
            if (g_settingsState.dictSelection >= total - (int)indices.size())
                g_settingsState.dictSelection = std::max(0, total - (int)indices.size() - 1);
            g_settingsState.dictNotice = "已删除";
        } else if ((key == 'c' || key == 'C') && !entries.empty()) {
            g_ime.clearUserDict(g_settingsState.dictKind);
            invalidateDictCache();
            g_settingsState.dictSelected.clear();
            g_settingsState.dictSelection = 0;
            g_settingsState.dictScroll = 0;
            g_settingsState.dictNotice = "已清空";
        } else if (key == 'e' || key == 'E') {
            g_settingsState.dictNotice = exportCurrentDict() ? "已导出" : "导出失败";
        } else if (key == 'i' || key == 'I') {
            g_settingsState.dictNotice = dictImportSummary(importCurrentDict());
            invalidateDictCache();
        }
        drawDictList();
        return APP_SETTINGS;
    }

    if (g_settingsState.mode == SETTINGS_DICT_ADD) {
        if (g_settingsState.dictAddImeActive && key != 0) {
            std::string imeOut;
            if (g_ime.handleKey(key, imeOut)) {
                if (!imeOut.empty()) {
                    g_settingsState.dictAddBuffer.insert(g_settingsState.dictAddCursor, imeOut);
                    g_settingsState.dictAddCursor += (int)imeOut.length();
                }
                drawDictAdd();
                return APP_SETTINGS;
            }
        }
        if (key == KEY_IME_TOGGLE) {
            g_settingsState.dictAddImeActive = !g_settingsState.dictAddImeActive;
            g_ime.setActive(g_settingsState.dictAddImeActive);
        } else if (key == 0x1B) {
            g_settingsState.mode = SETTINGS_DICT_LIST;
            g_settingsState.dictAddBuffer.clear();
            g_settingsState.dictAddCursor = 0;
            g_settingsState.dictAddImeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x0A || key == 0x0D) {
            std::string code, word;
            if (parseDictAdd(g_settingsState.dictAddBuffer, code, word)) {
                g_ime.addUserDictEntry(g_settingsState.dictKind, code, word);
                invalidateDictCache();
            }
            g_settingsState.mode = SETTINGS_DICT_LIST;
            g_settingsState.dictAddBuffer.clear();
            g_settingsState.dictAddCursor = 0;
            g_settingsState.dictAddImeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x7F || key == 0x08) {
            eraseBeforeCursor(g_settingsState.dictAddBuffer, g_settingsState.dictAddCursor);
        } else if (key == KEY_LEFT) {
            moveCursorLeft(g_settingsState.dictAddBuffer, g_settingsState.dictAddCursor);
        } else if (key == KEY_RIGHT) {
            moveCursorRight(g_settingsState.dictAddBuffer, g_settingsState.dictAddCursor);
        } else if (key >= 0x20 && key <= 0x7E) {
            g_settingsState.dictAddBuffer.insert(g_settingsState.dictAddCursor, 1, (char)key);
            g_settingsState.dictAddCursor++;
        }
        drawDictAdd();
        return APP_SETTINGS;
    }

    // ── Edit mode ──────────────────────────────────────────────────────
    if (g_settingsState.editing) {
        if (g_settingsState.imeActive && key != 0) {
            std::string imeOut;
            if (g_ime.handleKey(key, imeOut)) {
                if (!imeOut.empty()) {
                    g_settingsState.editBuffer.insert(g_settingsState.editCursor, imeOut);
                    g_settingsState.editCursor += (int)imeOut.length();
                }
                ui_clear();
                auto &f = SETTINGS_FIELDS[g_settingsState.editField];
                ui_draw_text_centered(28, f.label, false, true);
                int sepY = 28 + g_font.descent() + 4;
                u8g2_DrawHLine(g_u8g2, 0, sepY, SCREEN_W);

                std::string display = g_settingsState.editBuffer;
                if (f.masked) display = std::string(display.length(), '*');
                if (display.empty()) display = " ";
                int textY = sepY + 4 + g_font.ascent();
                int cx = g_font.textWidth(display.substr(0, g_settingsState.editCursor).c_str());
                ui_draw_text(4, textY, display.c_str());

                std::string cursorChar = display.substr(g_settingsState.editCursor, 1);
                int cw = cursorChar.empty() || cursorChar == " " ? 8 : g_font.textWidth(cursorChar.c_str());
                u8g2_SetDrawColor(g_u8g2, 0);
                u8g2_DrawBox(g_u8g2, 4 + cx, textY + 4, cw, 3);
                u8g2_SetDrawColor(g_u8g2, 1);

                if (g_ime.composing()) drawIMEUIFullscreen();
                else ui_draw_status("Enter保存 Esc取消", imeStatusLabel(g_settingsState.imeActive).c_str());

                ui_commit();
                return APP_SETTINGS;
            }
        }

        if (key == KEY_IME_TOGGLE) {
            g_settingsState.imeActive = !g_settingsState.imeActive;
            g_ime.setActive(g_settingsState.imeActive);
            key = 0;
        }

        if (key == 0x1B) {
            g_settingsState.editing = false;
            g_settingsState.editBuffer.clear();
            g_settingsState.editCursor = 0;
            g_settingsState.imeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x0A || key == 0x0D) {
            auto &f = SETTINGS_FIELDS[g_settingsState.editField];
            g_settings.setString(f.key, g_settingsState.editBuffer);
            g_settingsState.editing = false;
            g_settingsState.editBuffer.clear();
            g_settingsState.editCursor = 0;
            g_settingsState.imeActive = false;
            g_ime.setActive(false);
        } else if (key == 0x7F || key == 0x08) {
            if (g_settingsState.editCursor > 0) {
                int prev = g_settingsState.editCursor - 1;
                while (prev > 0 && ((unsigned char)g_settingsState.editBuffer[prev] & 0xC0) == 0x80)
                    prev--;
                g_settingsState.editBuffer.erase(prev, g_settingsState.editCursor - prev);
                g_settingsState.editCursor = prev;
            }
        } else if (key == KEY_LEFT) {
            if (g_settingsState.editCursor > 0) {
                g_settingsState.editCursor--;
                while (g_settingsState.editCursor > 0 &&
                       ((unsigned char)g_settingsState.editBuffer[g_settingsState.editCursor] & 0xC0) == 0x80)
                    g_settingsState.editCursor--;
            }
        } else if (key == KEY_RIGHT) {
            if (g_settingsState.editCursor < (int)g_settingsState.editBuffer.length()) {
                g_settingsState.editCursor++;
                while (g_settingsState.editCursor < (int)g_settingsState.editBuffer.length() &&
                       ((unsigned char)g_settingsState.editBuffer[g_settingsState.editCursor] & 0xC0) == 0x80)
                    g_settingsState.editCursor++;
            }
        } else if (key >= 0x20 && key <= 0x7E) {
            g_settingsState.editBuffer.insert(g_settingsState.editCursor, 1, (char)key);
            g_settingsState.editCursor++;
        }

        ui_clear();
        auto &f = SETTINGS_FIELDS[g_settingsState.editField];
        ui_draw_text_centered(28, f.label, false, true);
        int sepY = 28 + g_font.descent() + 4;
        u8g2_DrawHLine(g_u8g2, 0, sepY, SCREEN_W);

        std::string display = g_settingsState.editBuffer;
        if (f.masked) display = std::string(display.length(), '*');

        int textY = sepY + 4 + g_font.ascent();
        int maxW = SCREEN_W - 8;
        std::vector<std::pair<int,int>> lines;
        int lineStart = 0;
        while (lineStart < (int)display.length()) {
            int lineEnd = lineStart;
            int lastGood = lineStart;
            while (lineEnd <= (int)display.length()) {
                int w = g_font.textWidth(display.substr(lineStart, lineEnd - lineStart).c_str());
                if (w > maxW) {
                    lineEnd = lastGood;
                    break;
                }
                lastGood = lineEnd;
                lineEnd++;
                while (lineEnd < (int)display.length() &&
                       ((unsigned char)display[lineEnd] & 0xC0) == 0x80)
                    lineEnd++;
            }
            if (lineEnd <= lineStart) lineEnd = lastGood;
            if (lineEnd <= lineStart) lineEnd = display.length();
            lines.push_back({lineStart, lineEnd});
            lineStart = lineEnd;
        }

        for (int i = 0; i < (int)lines.size(); i++) {
            std::string lineText = display.substr(lines[i].first, lines[i].second - lines[i].first);
            if (lineText.empty() && i == 0) lineText = " ";
            ui_draw_text(4, textY + i * FONT_H, lineText.c_str());
        }

        int cursorLine = 0;
        int cursorX = 0;
        for (int i = 0; i < (int)lines.size(); i++) {
            if (g_settingsState.editCursor >= lines[i].first && g_settingsState.editCursor <= lines[i].second) {
                cursorLine = i;
                std::string beforeCursor = display.substr(lines[i].first, g_settingsState.editCursor - lines[i].first);
                cursorX = g_font.textWidth(beforeCursor.c_str());
                break;
            }
        }

        std::string cursorChar = display.substr(g_settingsState.editCursor, 1);
        int cw = cursorChar.empty() || cursorChar == " " ? 8 : g_font.textWidth(cursorChar.c_str());
        u8g2_SetDrawColor(g_u8g2, 0);
        u8g2_DrawBox(g_u8g2, 4 + cursorX, textY + cursorLine * FONT_H + 4, cw, 3);
        u8g2_SetDrawColor(g_u8g2, 1);

        if (g_settingsState.imeActive && g_ime.composing()) drawIMEUIFullscreen();
        else ui_draw_status("Enter保存 Esc取消", imeStatusLabel(g_settingsState.imeActive).c_str());

        ui_commit();
        return APP_SETTINGS;
    }

    // ── Browse mode ────────────────────────────────────────────────────
    if (key == 'q' || key == 'Q' || key == 0x1B) {
        ctx.nextState = (g_quickEdit || g_fileEdit) ? APP_EDITOR : APP_MAIN;
        return ctx.nextState;
    }
    if (key == 'k' || key == KEY_UP) { if (g_settingsState.selection > 0) g_settingsState.selection--; }
    if (key == 'j' || key == KEY_DOWN) {
        int rows = settingsRowCount();
        if (g_settingsState.selection < rows - 1) g_settingsState.selection++;
    }
    if (key == 'd' || key == 'D') {
        SettingsRow rows[MAX_SETTINGS_ROWS];
        int n = settingsBuildRows(rows, MAX_SETTINGS_ROWS);
        int sel = g_settingsState.selection;
        if (sel >= 0 && sel < n && !rows[sel].header) {
            auto &f = SETTINGS_FIELDS[rows[sel].field];
            if (!f.action) g_settings.erase(f.key);
        }
    }
    if (key == 0x0A || key == 0x0D) {
        SettingsRow rows[MAX_SETTINGS_ROWS];
        int n = settingsBuildRows(rows, MAX_SETTINGS_ROWS);
        if (g_settingsState.selection >= n) g_settingsState.selection = n > 0 ? n - 1 : 0;
        if (g_settingsState.selection < 0) g_settingsState.selection = 0;
        SettingsRow selRow = rows[g_settingsState.selection];
        if (selRow.header) {
            s_groupExpanded[selRow.group] = !s_groupExpanded[selRow.group];
            return APP_SETTINGS;
        }
        auto &f = SETTINGS_FIELDS[selRow.field];
        if (f.action) {
            if (strcmp(f.key, "_app_mode") == 0) {
                g_settings.setString("app_mode", nextAppMode(g_settings.appMode()));
                ctx.statusMessage = "切换模式需重启生效";
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_journal_template") == 0) {
                refreshTemplateEntries();
                g_settingsState.mode = SETTINGS_TPL_LIST;
                drawSettingsBrowse(false);
                drawTemplateListPopup();
                ui_draw_status("↑↓选择 Enter确定 Esc取消", "");
                ui_commit();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_journal_template_preview") == 0) {
                std::string error;
                if (!prepareTemplatePreview(error)) {
                    ctx.statusMessage = error;
                    return APP_SETTINGS;
                }
                g_settingsState.mode = SETTINGS_TPL_PREVIEW;
                drawTemplatePreview();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_home_view") == 0) {
                std::string next = (g_settings.homeView() == "month") ? "week" : "month";
                g_settings.setString("home_view", next);
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_editor_orientation") == 0) {
                std::string next = (g_settings.editorOrientation() == "vertical") ? "horizontal" : "vertical";
                g_settings.setString("editor_orientation", next);
                settingsClampSelection();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_flomo_token") == 0) {
                std::string email = g_settings.flomoEmail();
                std::string pass = g_settings.flomoPassword();
                if (email.empty() || pass.empty()) {
                    ui_clear(); ui_show_message_centered("请先设置Flomo邮箱和密码");
                    vTaskDelay(pdMS_TO_TICKS(2000)); return APP_SETTINGS;
                }
                bool wifiWas = g_wifi.isConnected();
                if (!wifiWas) {
                    ui_clear(); ui_show_message_centered("正在连接WiFi..."); ui_commit();
                    if (!connect_wifi_from_settings()) {
                        ui_clear(); ui_show_message_centered("WiFi连接失败");
                        vTaskDelay(pdMS_TO_TICKS(2000)); return APP_SETTINGS;
                    }
                }
                ui_clear(); ui_show_message_centered("正在生成Token..."); ui_commit();
                g_flomo.configure(email, pass);
                std::string token = g_flomo.login();
                if (!token.empty()) {
                    g_flomo.setCachedToken(token);
                    ui_clear(); ui_show_message_centered("Token生成成功 ✓");
                } else {
                    ui_clear(); ui_show_message_centered("Flomo登录失败");
                }
                if (!wifiWas) g_wifi.disconnect();
                vTaskDelay(pdMS_TO_TICKS(2000)); return APP_SETTINGS;
            }
            if (strcmp(f.key, "_sync_time") == 0) {
                bool wifiWas = g_wifi.isConnected();
                if (!wifiWas) {
                    ui_clear(); ui_show_message_centered("正在连接WiFi..."); ui_commit();
                    if (!connect_wifi_from_settings()) {
                        ui_clear(); ui_show_message_centered("WiFi连接失败");
                        vTaskDelay(pdMS_TO_TICKS(2000)); return APP_SETTINGS;
                    }
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                std::string ntp = g_settings.ntpServer();
                std::string tz = g_settings.timezone();
                if (tz.empty()) tz = "CST-8";
                if (ntp.empty()) {
                    ui_clear(); ui_show_message_centered("请先设置NTP服务器");
                    vTaskDelay(pdMS_TO_TICKS(2000));
                } else {
                    esp_sntp_stop();
                    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
                    esp_sntp_setservername(0, ntp.c_str());
                    esp_sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
                    esp_sntp_init();
                    setenv("TZ", tz.c_str(), 1);
                    tzset();
                    time_t now = 0;
                    for (int i = 0; i < 100; i++) {
                        vTaskDelay(pdMS_TO_TICKS(200));
                        if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
                            time(&now);
                            break;
                        }
                    }
                    if (now > 1704067200) {
                        struct tm *tm = localtime(&now);
                        char ts[64];
                        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", tm);
                        g_rtc.setTime(now);
                        esp_sntp_stop();
                        char msg[80];
                        snprintf(msg, sizeof(msg), "同步成功: %s", ts);
                        ui_clear(); ui_show_message_centered(msg);
                    } else {
                        esp_sntp_stop();
                        ui_clear(); ui_show_message_centered("时间同步失败");
                    }
                    vTaskDelay(pdMS_TO_TICKS(2000));
                }
                if (!wifiWas) g_wifi.disconnect();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_file_mgr") == 0) {
                ctx.nextState = APP_FILE_MANAGER;
                return APP_FILE_MANAGER;
            }
            if (strcmp(f.key, "_usb_msc") == 0) {
                if (!g_journal.isMounted()) {
                    ctx.statusMessage = "SD卡未挂载";
                    return APP_SETTINGS;
                }
                ctx.nextState = APP_USB_MSC;
                return APP_USB_MSC;
            }
            if (strcmp(f.key, "_dict_mgr") == 0) {
                g_ime.ensureUserDictLoaded();
                g_settingsState.mode = SETTINGS_DICT_CHOOSE;
                g_settingsState.dictSelection = 0;
                g_settingsState.dictScroll = 0;
                g_settingsState.dictSelected.clear();
                g_settingsState.dictSearchBuffer.clear();
                drawDictChoose();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_bt_manage") == 0) {
                ctx.nextState = APP_BT_MANAGE;
                return APP_BT_MANAGE;
            }
            if (strcmp(f.key, "_wifi_scan") == 0) {
                wifiDialogOpen();
                drawSettingsBrowse(false);
                drawWifiListPopup();
                ui_draw_status("正在扫描附近WiFi...", "");
                ui_commit();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_voice_asr_service") == 0) {
                g_settings.setString("voice_asr_service",
                    voiceAsrServiceNext(voiceAsrServiceIndex(g_settings.voiceAsrService().c_str())));
                settingsClampSelection();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_polish_prompt") == 0) {
                ctx.nextState = APP_POLISH_PROMPT;
                return APP_POLISH_PROMPT;
            }
            if (strcmp(f.key, "_font_size") == 0) {
                int curSize = g_settings.fontSize();
                int newSize = (curSize == 22) ? 18 : 22;
                g_settings.setString("font_size", std::to_string(newSize));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_line_spacing") == 0) {
                g_settings.setString("line_spacing",
                    lineSpacingNext(lineSpacingIndex(g_settings.lineSpacingMode().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_input_mode") == 0) {
                std::string next = (g_settings.inputMode() == "typewriter") ? "normal" : "typewriter";
                g_settings.setString("input_mode", next);
                settingsClampSelection();
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_ime_fuzzy") == 0) {
                g_settings.setString("ime_fuzzy",
                    imeFuzzyNext(imeFuzzyIndex(g_settings.imeFuzzy().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_ime_v_mode") == 0) {
                g_settings.setString("ime_v_mode",
                    imeVModeNext(imeVModeIndex(g_settings.imeVMode().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_ime_predict_mode") == 0) {
                g_settings.setString("ime_predict_mode",
                    imePredictNext(imePredictIndex(g_settings.imePredictMode().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_letter_sel_key") == 0) {
                g_settings.setString("letter_sel_key",
                    letterSelNext(letterSelIndex(g_settings.letterSelKey().c_str())));
                return APP_SETTINGS;
            }
            if (strncmp(f.key, "_ime_func_key", 13) == 0) {
                const char slotDigit = f.key[13];
                if (slotDigit >= '1' && slotDigit <= '5') {
                    const int slot = slotDigit - '1';
                    const std::string cur = g_settings.imeFuncCommitKey(slot);
                    const int idx = IME::funcKeyOptionIndex(cur.c_str());
                    const int n = IME::funcKeyOptionCount();
                    g_settings.setString("ime_func_key" + std::to_string(slot + 1),
                        IME::funcKeyOptionKey((idx + 1) % n));
                }
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_click_volume") == 0) {
                static const int LV[] = {0, 20, 40, 60, 80, 100};
                const int n = (int)(sizeof(LV) / sizeof(LV[0]));
                int cur = g_settings.typingClickVolume(), idx = 0;
                for (int i = 0; i < n; i++) if (LV[i] == cur) { idx = i; break; }
                g_settings.setString("click_volume", std::to_string(LV[(idx + 1) % n]));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_click_chinese") == 0) {
                g_settings.setString("click_chinese",
                    clickChineseNext(clickChineseIndex(g_settings.clickChineseMode().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_click_timbre") == 0) {
                g_settings.setString("click_timbre",
                    timbreNext(timbreIndex(g_settings.typingClickTimbre().c_str())));
                return APP_SETTINGS;
            }
            if (strcmp(f.key, "_vertical_ref_line_style") == 0) {
                g_settings.setString("vertical_ref_line_style",
                    verticalRefLineStyleNext(verticalRefLineStyleIndex(g_settings.verticalReferenceLineStyle().c_str())));
                return APP_SETTINGS;
            }
        } else if (isToggleField(f.key)) {
            // 开/关切换:存 "1"(开) 或 "0"(关)
            bool next = !toggleValue(f.key);
            g_settings.setString(f.key, next ? "1" : "0");
            if (strcmp(f.key, "click_enabled") == 0) {
                if (!next) typingClickRelease();
                settingsClampSelection();
            } else if (strcmp(f.key, "night_mode") == 0) {
                // 整帧发送前反转缓冲,立即生效无需重启。逻辑画面可能逐字节不变,
                // 丢弃快照强制下一次 ui_commit 重发,否则屏幕不会切过去。
                ui_set_night_mode(next);
                ui_invalidate_snapshot();
            }
        } else {
            g_settingsState.editField = selRow.field;
            g_settingsState.editBuffer = g_settings.getString(f.key);
            g_settingsState.editCursor = (int)g_settingsState.editBuffer.length();
            g_settingsState.editing = true;
            g_settingsState.imeActive = false;
        }
    }

    drawSettingsBrowse();
    return APP_SETTINGS;
}

// 设置浏览页（组标题 + 当前分组展开的条目）。模板浮层/预览返回后也复用它。
static void drawSettingsBrowse(bool doCommit) {
    ui_clear(); int y = FONT_H;
    ui_draw_text_centered(y, "设置", false, true);
    y += FONT_H;
    // 标题下加分隔线, 与标题/首行各留约 3px 空白
    u8g2_DrawHLine(g_u8g2, 8, y - 14, SCREEN_W - 16);
    y += 6;
    // 每行在字高外多留 5px, 22pt 字体挤在一起时太难分辨
    const int rowH = FONT_H + 5;
    int visible = (SCREEN_H - g_font.descent() - y) / rowH + 1;
    int rowCount = settingsRowCount();
    if (g_settingsState.selection >= rowCount)
        g_settingsState.selection = rowCount > 0 ? rowCount - 1 : 0;
    int selRow = g_settingsState.selection;
    if (selRow < g_settingsState.scroll) g_settingsState.scroll = selRow;
    if (selRow >= g_settingsState.scroll + visible)
        g_settingsState.scroll = selRow - visible + 1;
    if (g_settingsState.scroll > rowCount - visible)
        g_settingsState.scroll = rowCount > visible ? rowCount - visible : 0;

    SettingsRow rows[MAX_SETTINGS_ROWS];
    settingsBuildRows(rows, MAX_SETTINGS_ROWS);
    for (int i = 0; i < visible && (g_settingsState.scroll + i) < rowCount; i++) {
        int row = g_settingsState.scroll + i;
        bool sel = (row == selRow);
        if (rows[row].header) {
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "%s %s",
                     s_groupExpanded[rows[row].group] ? "▼" : "+",
                     settingsGroupLabel(rows[row].group));
            ui_draw_text(8, y + i * rowH, hdr, sel, true);
            continue;
        }
        auto &f = SETTINGS_FIELDS[rows[row].field];
        char buf[80];
        if (f.action) {
            if (strcmp(f.key, "_font_size") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %dpt", f.label, g_settings.fontSize());
            } else if (strcmp(f.key, "_line_spacing") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         LINE_SPACING_OPTS[lineSpacingIndex(g_settings.lineSpacingMode().c_str())].label);
            } else if (strcmp(f.key, "_polish_prompt") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         g_settings.polishPrompt().empty() ? "(未设置)" : "(已设置)");
            } else if (strcmp(f.key, "_app_mode") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         appModeLabel(g_settings.appMode()));
            } else if (strcmp(f.key, "_journal_template") == 0) {
                std::string disp;
                if (!journalTemplateEnabled()) {
                    disp = "无（已关闭）";
                } else {
                    std::string sel = journalTemplateSelected();
                    disp = sel.empty() ? "(未选择)" : journalTemplateDisplayName(sel);
                }
                disp = fitTextWidth(disp, 170);
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label, disp.c_str());
            } else if (strcmp(f.key, "_journal_template_preview") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s", f.label);
            } else if (strcmp(f.key, "_home_view") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         g_settings.homeView() == "month" ? "月视图" : "周视图");
            } else if (strcmp(f.key, "_editor_orientation") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         g_settings.editorOrientation() == "vertical" ? "竖排" : "横排");
            } else if (strcmp(f.key, "_vertical_ref_line_style") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         VERTICAL_REF_LINE_STYLE_OPTS[verticalRefLineStyleIndex(g_settings.verticalReferenceLineStyle().c_str())].label);
            } else if (strcmp(f.key, "_wifi_scan") == 0) {
                std::string ssid = g_settings.wifiSsid();
                std::string disp = ssid.empty() ? "(未设置)" : fitTextWidth(ssid, 130);
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label, disp.c_str());
            } else if (strcmp(f.key, "_input_mode") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         g_settings.inputMode() == "typewriter" ? "打字机模式" : "正常模式");
            } else if (strcmp(f.key, "_ime_fuzzy") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s%s", f.label,
                         IME_FUZZY_OPTS[imeFuzzyIndex(g_settings.imeFuzzy().c_str())].label,
                         restartRequiredField(f.key) ? " 重启" : "");
            } else if (strcmp(f.key, "_ime_v_mode") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         IME_V_MODE_OPTS[imeVModeIndex(g_settings.imeVMode().c_str())].label);
            } else if (strcmp(f.key, "_ime_predict_mode") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         IME_PREDICT_OPTS[imePredictIndex(g_settings.imePredictMode().c_str())].label);
            } else if (strcmp(f.key, "_letter_sel_key") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         LETTER_SEL_OPTS[letterSelIndex(g_settings.letterSelKey().c_str())].label);
            } else if (strncmp(f.key, "_ime_func_key", 13) == 0) {
                const char slotDigit = f.key[13];
                const int slot = (slotDigit >= '1' && slotDigit <= '5') ? slotDigit - '1' : -1;
                const std::string cur = slot >= 0 ? g_settings.imeFuncCommitKey(slot) : "space";
                const int idx = IME::funcKeyOptionIndex(cur.c_str());
                snprintf(buf, sizeof(buf), "▶ %s: %s %s", f.label,
                         IME::funcKeyOptionSymbol(idx), IME::funcKeyOptionLabel(idx));
            } else if (strcmp(f.key, "_click_chinese") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         CLICK_CHINESE_OPTS[clickChineseIndex(g_settings.clickChineseMode().c_str())].label);
            } else if (strcmp(f.key, "_click_volume") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %d%%", f.label, g_settings.typingClickVolume());
            } else if (strcmp(f.key, "_click_timbre") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         TIMBRE_OPTS[timbreIndex(g_settings.typingClickTimbre().c_str())].label);
            } else if (strcmp(f.key, "_voice_asr_service") == 0) {
                snprintf(buf, sizeof(buf), "▶ %s: %s", f.label,
                         VOICE_ASR_SERVICE_OPTS[voiceAsrServiceIndex(g_settings.voiceAsrService().c_str())].label);
            } else {
                snprintf(buf, sizeof(buf), "▶ %s", f.label);
            }
        } else if (isToggleField(f.key)) {
            snprintf(buf, sizeof(buf), "%s:%s%s", f.label, toggleValue(f.key) ? "开" : "关",
                     restartRequiredField(f.key) ? " 重启" : "");
        } else {
            std::string value = g_settings.getString(f.key);
            std::string display;
            if (value.empty()) display = "(未设置)";
            else if (f.masked) display = "********";
            else display = value;
            snprintf(buf, sizeof(buf), "%s:%s", f.label, display.c_str());
        }
        ui_draw_text(8, y + i * rowH, buf, sel);
    }
    if (doCommit) ui_commit();
}

// ── 剪贴板历史菜单粘贴入口 ───────────────────────────────────────────────
bool screen_settings_paste_text(const std::string &text) {
    if (text.empty()) return false;
    if (g_settingsState.mode == SETTINGS_WIFI_PASS) {
        // WPA2 口令是 32..126 的可打印 ASCII; 剪贴板里的中文/控制字符/
        // 换行都滤掉, 免得手输时进不去、粘贴却能塞进去的怪状态。
        std::string ins;
        for (char ch : clipboardFlattenSingleLine(text)) {
            unsigned char b = (unsigned char)ch;
            if (b >= 0x20 && b <= 0x7E) ins.push_back(ch);
        }
        if (ins.empty()) return false;
        size_t room = g_settingsState.wifiPassBuffer.size() >= 63
                          ? 0 : 63 - g_settingsState.wifiPassBuffer.size();
        if (room == 0) return false;
        if (ins.size() > room) ins.resize(room);
        g_settingsState.wifiPassBuffer.insert(g_settingsState.wifiPassCursor, ins);
        g_settingsState.wifiPassCursor += (int)ins.size();
        return true;
    }
    if (g_settingsState.mode == SETTINGS_DICT_LIST && g_settingsState.dictSearching) {
        std::string ins = clipboardFlattenSingleLine(text);
        g_settingsState.dictSearchBuffer.insert(g_settingsState.dictSearchCursor, ins);
        g_settingsState.dictSearchCursor += (int)ins.length();
        g_settingsState.dictSelection = 0;
        g_settingsState.dictScroll = 0;
        g_settingsState.dictFilterCacheValid = false;
        return true;
    }
    if (g_settingsState.mode == SETTINGS_DICT_ADD) {
        std::string ins = clipboardFlattenSingleLine(text);
        g_settingsState.dictAddBuffer.insert(g_settingsState.dictAddCursor, ins);
        g_settingsState.dictAddCursor += (int)ins.length();
        return true;
    }
    if (g_settingsState.editing) {
        std::string ins = clipboardFlattenSingleLine(text);
        g_settingsState.editBuffer.insert(g_settingsState.editCursor, ins);
        g_settingsState.editCursor += (int)ins.length();
        return true;
    }
    return false;
}
