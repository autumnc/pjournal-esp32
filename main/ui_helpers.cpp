#include "ui_helpers.h"
#include "font_renderer.h"
#include "markdown_render.h"
#include "wifi_manager.h"
#include "settings_manager.h"
#include "ime/IME.h"
#include "bt_keyboard.h"
#include <cstdlib>
#include <cstring>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include "u8g2.h"

extern u8g2_t *g_u8g2;

// ── Battery ADC ──────────────────────────────────────────────────────────
static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static bool s_battery_inited = false;

void battery_init() {
    adc_cali_curve_fitting_config_t cali_config = {};
    cali_config.unit_id = ADC_UNIT_1;
    cali_config.atten = ADC_ATTEN_DB_12;
    cali_config.bitwidth = ADC_BITWIDTH_12;
    if (adc_cali_create_scheme_curve_fitting(&cali_config, &s_cali_handle) != ESP_OK) return;
    adc_oneshot_unit_init_cfg_t init_config1 = {};
    init_config1.unit_id = ADC_UNIT_1;
    if (adc_oneshot_new_unit(&init_config1, &s_adc_handle) != ESP_OK) return;
    adc_oneshot_chan_cfg_t config = {};
    config.bitwidth = ADC_BITWIDTH_12;
    config.atten = ADC_ATTEN_DB_12;
    if (adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_3, &config) != ESP_OK) return;
    s_battery_inited = true;
}

int battery_pct() {
    if (!s_battery_inited) return -1;
    static int64_t last_read_us = 0;
    static int cached = -1;
    int64_t now = esp_timer_get_time();
    if (last_read_us != 0 && (now - last_read_us) < 5000000)
        return cached;
    last_read_us = now;
    // 每个 5s 采样点采 8 次取均值,降低单次 ADC 抖动
    float sum = 0.0f;
    int ok = 0;
    for (int i = 0; i < 8; i++) {
        int raw;
        if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_3, &raw) != ESP_OK) continue;
        int mv;
        if (adc_cali_raw_to_voltage(s_cali_handle, raw, &mv) != ESP_OK) continue;
        sum += mv * 0.001f * 3.0f;
        ok++;
    }
    if (ok == 0) return cached;
    // 跨采样点 EMA 平滑,防止电量显示跳变(在电压域平滑,避免 LUT 折点处产生毛刺)
    static float ema_voltage = 0.0f;
    static bool ema_inited = false;
    float v = sum / ok;
    if (!ema_inited) { ema_voltage = v; ema_inited = true; }
    else ema_voltage = 0.3f * v + 0.7f * ema_voltage;
    v = ema_voltage;
    static const float lut[][2] = {
        {4.12f, 100}, {4.08f, 92}, {4.02f, 82},
        {3.96f, 70},  {3.90f, 58}, {3.84f, 47},
        {3.78f, 37},  {3.72f, 28}, {3.66f, 20},
        {3.60f, 14},  {3.54f, 9},  {3.48f, 6},
        {3.40f, 3},   {3.30f, 1},  {3.00f, 0},
    };
    if (v >= lut[0][0]) { cached = (int)lut[0][1]; }
    else if (v <= lut[14][0]) { cached = 0; }
    else {
        for (int i = 0; i < 14; i++) {
            if (v >= lut[i+1][0] && v < lut[i][0]) {
                float t = (v - lut[i+1][0]) / (lut[i][0] - lut[i+1][0]);
                cached = (int)(lut[i+1][1] + t * (lut[i][1] - lut[i+1][1]) + 0.5f);
                break;
            }
        }
    }
    return cached;
}

// 设备电池文本:"[电池图标] 电量";电量未知时返回空串
// 图标为 PUA 码点,drawText 会渲染成符号
std::string battery_text() {
    int bpct = battery_pct();
    if (bpct < 0) return "";
    char buf[24];
    // U+E001 电池图标(图标后不加空格,紧贴电量)
    snprintf(buf, sizeof(buf), "\xEE\x80\x81%d%%", bpct);
    return buf;
}

// 设备电量 + 有蓝牙键盘时追加 " [蓝牙图标] 键盘电量"
std::string battery_status_text() {
    std::string s = battery_text();
    if (s.empty()) return "";
    if (g_bt.isConnected()) {
        int kb = g_bt.keyboardBatteryPct();
        // U+E002 蓝牙图标,前导空格作为与电池组的间隔
        char buf[24];
        if (kb >= 0)
            snprintf(buf, sizeof(buf), " \xEE\x80\x82%d%%", kb);
        else
            snprintf(buf, sizeof(buf), " \xEE\x80\x82--");
        s += buf;
    }
    return s;
}

// ── 纯图标电量(电平图标,无数字) ──────────────────────────────────────
// U+E018..E022 设备充电电平: 0=不足10%, 1..9=10%~90%, 10=100%
static const char *const s_devBatteryIcons[11] = {
    "\xEE\x80\x98", "\xEE\x80\x99", "\xEE\x80\x9A", "\xEE\x80\x9B",
    "\xEE\x80\x9C", "\xEE\x80\x9D", "\xEE\x80\x9E", "\xEE\x80\x9F",
    "\xEE\x80\xA0", "\xEE\x80\xA1", "\xEE\x80\xA2",
};
// U+E023..E02D 蓝牙键盘电平: 0=不足10%, 1..9=10%~90%, 10=100%
static const char *const s_btBatteryIcons[11] = {
    "\xEE\x80\xA3", "\xEE\x80\xA4", "\xEE\x80\xA5", "\xEE\x80\xA6",
    "\xEE\x80\xA7", "\xEE\x80\xA8", "\xEE\x80\xA9", "\xEE\x80\xAA",
    "\xEE\x80\xAB", "\xEE\x80\xAC", "\xEE\x80\xAD",
};

static const char *batteryLevelIcon(int pct, const char *const icons[11]) {
    if (pct < 0) return nullptr;
    int lvl = pct / 10;
    if (lvl > 10) lvl = 10;
    return icons[lvl];
}

// 设备电池电平图标;电量未知返回空串。目前恒用充电图标(无充电检测,见 memory)。
std::string battery_icon_text() {
    int bpct = battery_pct();
    const char *ic = batteryLevelIcon(bpct, s_devBatteryIcons);
    if (!ic) return "";
    return ic;
}

// 设备电平图标 + 有蓝牙键盘时追加 " [蓝牙电平图标]"
std::string battery_icon_status_text() {
    std::string s = battery_icon_text();
    if (s.empty()) return "";
    if (g_bt.isConnected()) {
        int kb = g_bt.keyboardBatteryPct();
        const char *ic = (kb >= 0) ? batteryLevelIcon(kb, s_btBatteryIcons) : s_btBatteryIcons[0];
        s += " ";
        s += ic;
    }
    return s;
}

// ── Word wrap helpers ────────────────────────────────────────────────────
static int charCellWidth(unsigned char c) {
    return (c < 0x80) ? 1 : 2;
}

static int utf8CharLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

int byteToCells(const std::string &line, int byteOffset) {
    int cells = 0;
    for (int i = 0; i < byteOffset; ) {
        cells += charCellWidth((unsigned char)line[i]);
        i += utf8CharLen((unsigned char)line[i]);
    }
    return cells;
}

int cellsToByte(const std::string &line, int start, int end, int targetCells) {
    int cells = byteToCells(line, start);
    for (int ci = start; ci < end; ) {
        unsigned char c = (unsigned char)line[ci];
        int cc = charCellWidth(c);
        if (cells + cc > targetCells) {
            return (targetCells - cells <= cells + cc - targetCells) ? ci : ci + utf8CharLen(c);
        }
        cells += cc;
        ci += utf8CharLen(c);
    }
    return end;
}

// Leading markdown block marker length in bytes (0 if the line doesn't start
// with one). Keeps the marker ("# ", "> ", "- ", "- [ ] ", "1. ", ...) from
// being split onto its own vrow by the space word-break below. Nested list
// markers include their leading whitespace (mdListMarker.start).
static int mdPrefixLen(const std::string &line) {
    MdListMarker m = mdListMarker(line);
    if (m.ok) return m.start + m.len;
    int len = (int)line.size();
    if (len >= 2 && line[0] == '>' && line[1] == ' ') return 2;
    int h = 0;
    while (h < len && h < 6 && line[h] == '#') h++;
    if (h >= 1 && h < len && line[h] == ' ') return h + 1;
    return 0;
}

// Cells reserved per vrow for the RENDERED block indent so wrapped content
// doesn't overrun the screen. Must match markdown_render.cpp layout: heading at
// cell 2, list/task at marker cells (content at start+cells), quote 4 cells
// (bar at cell 4 + 2px gap). Nested markers reserve leading ws + marker cells.
static int mdIndentCells(const std::string &line) {
    MdListMarker m = mdListMarker(line);
    if (m.ok) return m.start + m.cells;
    int len = (int)line.size();
    if (len >= 2 && line[0] == '>' && line[1] == ' ') return 4;
    return mdPrefixLen(line) > 0 ? 2 : 0;  // heading
}

int textLineSpacing() {
    return g_font.lineHeight() + g_settings.lineSpacingGap();
}

std::vector<VRow> buildVrows(const std::vector<std::string> &lines,
                             const std::vector<MdLineInfo> *mdInfoIn,
                             const std::set<int> *foldedHeadings,
                             int reserveCells) {
    std::vector<VRow> vrows;
    bool firstLineIndent = g_settings.firstLineIndent();
    std::vector<MdLineInfo> localInfo;
    const std::vector<MdLineInfo> *mdInfoPtr = mdInfoIn;
    if (!mdInfoPtr && firstLineIndent) {
        localInfo = mdClassifyLines(lines);
        mdInfoPtr = &localInfo;
    }
    std::vector<char> hidden = mdFoldHiddenLines(lines, mdInfoPtr, foldedHeadings);
    bool folding = foldedHeadings && !foldedHeadings->empty();
    for (int li = 0; li < (int)lines.size(); li++) {
        if (folding && hidden[li]) continue;
        const auto &line = lines[li];
        int len = (int)line.length();
        int firstIndent = 0;
        if (firstLineIndent && mdInfoPtr) {
            const MdLineInfo &info = (*mdInfoPtr)[li];
            if (info.headingLevel == 0 && !info.list && !info.task &&
                !info.quote && !info.inCodeBlock && !info.hr) {
                firstIndent = 4;  // two Chinese-width characters
            }
        }
        if (len == 0) {
            // 空行也按首行缩进占位,光标落在缩进后的位置而不是顶格
            vrows.push_back({li, 0, 0, firstIndent});
            continue;
        }
        int maxc = SCREEN_W / g_font.halfAdvance() - reserveCells;
        if (maxc < 1) maxc = 1;
        int indent = mdIndentCells(line);
        // 折叠标题行渲染为「级别图标 + uF09DA 折叠标志」共 4 格,比未折叠多 2 格;
        // 折行预留须同步加宽,否则换行处内容会画到屏幕右缘之外。
        if (folding && mdInfoPtr && (*mdInfoPtr)[li].headingLevel > 0 &&
            !(*mdInfoPtr)[li].inCodeBlock && foldedHeadings->count(li)) {
            indent = 4;
        }
        int prefixEnd = mdPrefixLen(line);
        int pos = 0;
        while (pos < len) {
            int cells = 0;
            int end = pos;
            int lastBreak = -1;
            int pe = (pos == 0) ? prefixEnd : 0;  // only the first vrow has the marker
            // cap 用标记的格数而非字节数(pe):CJK 标记(如 `一、`/`1、`)字节数大于格数,
            // 用 pe 会让首 vrow 内容多塞几格、画到屏幕右缘之外。
            int rowIndent = (pos == 0) ? firstIndent : 0;
            int cap = maxc - indent - rowIndent + ((pos == 0) ? byteToCells(line, prefixEnd) : 0);
            if (cap > maxc) cap = maxc;
            if (cap < 1) cap = 1;
            while (end < len) {
                unsigned char c = (unsigned char)line[end];
                int cc = charCellWidth(c);
                if (cells + cc > cap) break;
                cells += cc;
                int clen = utf8CharLen(c);
                if (c == ' ' && end >= pe) {
                    lastBreak = end + 1;
                } else if (c >= 0x80 && end >= pe) {
                    // CJK: 每个汉字都允许折行。否则连续无空格中文被当作一个单词,
                    // 英文+空格+汉字时会固定在空格处折行,英文行尾留大片空白。
                    lastBreak = end + clen;
                }
                end += clen;
            }
            if (end >= len) {
                vrows.push_back({li, pos, len, rowIndent});
                break;
            }
            if (lastBreak > pos) {
                vrows.push_back({li, pos, lastBreak, rowIndent});
                pos = lastBreak;
                while (pos < len && line[pos] == ' ') pos++;
            } else {
                vrows.push_back({li, pos, end, rowIndent});
                pos = end;
            }
        }
    }
    return vrows;
}

// ── 横排段落间距 ──────────────────────────────────────────────────────────
// 日记段落之间不加空行,硬换行即段落边界。相邻两个普通正文行之间额外留
// PARAGRAPH_GAP;空行同样按正文行参与间距(它只是没字的一行),这样空行光标
// 的纵向位置与「在该行打字后」完全一致,不会偏高一个 PARAGRAPH_GAP,打字时
// 整行也不会往下跳。Markdown 结构行(标题/列表/引用/代码/分隔线)保持紧凑。
static bool mdProseLine(const MdLineInfo &i) {
    return i.headingLevel == 0 && !i.list && !i.task && !i.quote &&
           !i.inCodeBlock && !i.hr;
}

int vrowGapBefore(const std::vector<VRow> &vrows, int idx,
                  const std::vector<MdLineInfo> *mdInfo) {
    if (idx <= 0 || idx >= (int)vrows.size()) return 0;
    const VRow &cur = vrows[idx];
    const VRow &prev = vrows[idx - 1];
    if (cur.start != 0 || cur.lineIdx == prev.lineIdx) return 0;  // 段内折行
    if (mdInfo) {
        if (cur.lineIdx >= (int)mdInfo->size() || prev.lineIdx >= (int)mdInfo->size())
            return PARAGRAPH_GAP;
        if (!mdProseLine((*mdInfo)[cur.lineIdx]) || !mdProseLine((*mdInfo)[prev.lineIdx]))
            return 0;
    }
    return PARAGRAPH_GAP;
}

// 第 idx 行基线相对第 anchor 行基线(两者均 >= 0)的距离。
static int vrowOffset(const std::vector<VRow> &vrows, int anchor, int idx,
                      const std::vector<MdLineInfo> *mdInfo) {
    int off = 0;
    for (int k = anchor + 1; k <= idx; k++)
        off += textLineSpacing() + vrowGapBefore(vrows, k, mdInfo);
    return off;
}

int vrowOffsetFrom(const std::vector<VRow> &vrows, int scroll, int idx,
                   const std::vector<MdLineInfo> *mdInfo) {
    if (idx <= scroll) return 0;
    int lead = scroll < 0 ? -scroll : 0;
    int base = scroll < 0 ? 0 : scroll;
    return lead * textLineSpacing() + vrowOffset(vrows, base, idx, mdInfo);
}

// 可视判据:基线离顶部 off 的行,其字身下缘 off+descent 仍在 height 内。
static bool vrowFits(int off, int height) {
    return off + g_font.descent() <= height;
}

int vrowFitCount(const std::vector<VRow> &vrows, int scroll, int height,
                 const std::vector<MdLineInfo> *mdInfo) {
    int lead = scroll < 0 ? -scroll : 0;
    int base = scroll < 0 ? 0 : scroll;
    int rem = height - lead * textLineSpacing();
    int n = lead;
    int off = 0;
    int idx = base;
    while (rem > 0 && idx < (int)vrows.size()) {
        if (!vrowFits(off, rem)) break;
        n++;
        idx++;
        off += textLineSpacing() + vrowGapBefore(vrows, idx, mdInfo);
    }
    return n < 1 ? 1 : n;
}

int vrowScrollToShow(const std::vector<VRow> &vrows, int idx, int height,
                     const std::vector<MdLineInfo> *mdInfo) {
    if (idx < 0) return 0;
    if (idx >= (int)vrows.size()) idx = (int)vrows.size() - 1;
    int s = idx, off = 0;
    while (s > 0) {
        int step = textLineSpacing() + vrowGapBefore(vrows, s, mdInfo);
        if (!vrowFits(off + step, height)) break;
        off += step;
        s--;
    }
    return s;
}

int vrowScrollCenter(const std::vector<VRow> &vrows, int idx, int height,
                     const std::vector<MdLineInfo> *mdInfo) {
    if (idx < 0) return 0;
    int half = height / 2;
    int s = idx, off = 0;
    while (s > 0) {
        int step = textLineSpacing() + vrowGapBefore(vrows, s, mdInfo);
        if (off + step > half) break;
        off += step;
        s--;
    }
    // 光标上方不足半屏时用负 slot 补足顶部留白(保留打字机模式原有观感)
    if (s == 0 && off < half)
        return -((half - off + textLineSpacing() - 1) / textLineSpacing());
    return s;
}

// ── IME singleton ─────────────────────────────────────────────────────────
IME &g_ime = IME::getInstance();

// ── IME drawing helper ────────────────────────────────────────────────────
int imeStatusPanelTopY() {
    return STATUS_Y - 67;
}

int imeFullscreenPanelTopY() {
    return SCREEN_H - (2 * FONT_H + 8);
}

int imeCandidateLineWidth() {
    return SCREEN_W - 12;
}

std::string imeStatusLabel(bool active) {
    if (!active) return "EN";
    if (g_ime.isDeleteMode()) return "[删]";
    if (g_ime.english()) return "[英]";
    std::string label = "[中]";
    label += g_ime.fullwidth() ? "\xe2\x97\x8f" : "\xe2\x97\x90";
    label += g_ime.trad() ? "繁" : "简";
    return label;
}

static void popUtf8Char(std::string &s) {
    if (s.empty()) return;
    size_t pos = s.size() - 1;
    while (pos > 0 && (((unsigned char)s[pos] & 0xC0) == 0x80)) pos--;
    s.erase(pos);
}

static std::string fitTextWidth(const std::string &text, int maxW) {
    if (maxW <= 0) return "";
    if (g_font.textWidth(text.c_str()) <= maxW) return text;
    const std::string ell = "...";
    if (g_font.textWidth(ell.c_str()) > maxW) return "";
    std::string out = text;
    while (!out.empty() && g_font.textWidth((out + ell).c_str()) > maxW)
        popUtf8Char(out);
    return out.empty() ? ell : out + ell;
}

static std::string shiftUtf8Char(std::string &s) {
    if (s.empty()) return "";
    size_t len = utf8CharLen((unsigned char)s[0]);
    std::string ch = s.substr(0, len);
    s.erase(0, len);
    return ch;
}

static std::string fitTextWidthMiddle(const std::string &text, int maxW) {
    if (maxW <= 0) return "";
    if (g_font.textWidth(text.c_str()) <= maxW) return text;
    const std::string ell = "...";
    if (g_font.textWidth(ell.c_str()) > maxW) return "";
    std::string head = text;
    std::string tail;
    bool trimHead = false;
    while (!head.empty() && g_font.textWidth((head + ell + tail).c_str()) > maxW) {
        if (trimHead) {
            tail = shiftUtf8Char(head) + tail;
        } else {
            popUtf8Char(head);
        }
        trimHead = !trimHead;
    }
    return head.empty() ? fitTextWidth(text, maxW) : head + ell + tail;
}

void drawIMEUI(int baseY, bool anchorBottom) {
    if (!g_ime.composing()) return;

    std::string code = g_ime.displayCode();
    std::string mode = g_ime.modeLabel();
    if (!mode.empty()) code = code.empty() ? mode : (mode + " " + code);
    auto &cands = g_ime.candidates();
    int pageSize = g_ime.pageSize();
    int curPage = g_ime.currentPage();
    int totalPages = g_ime.totalPages();
    if (totalPages < 1) totalPages = 1;

    char pageInfo[32];
    snprintf(pageInfo, sizeof(pageInfo), "%d/%d", curPage, totalPages);

    u8g2_SetDrawColor(g_u8g2, 1);

    // anchorBottom: 行位与编辑器 compose 条一致(候选行贴面板底边,
    // 基线离底 descent+3,分割线、编码行依次向上),词库管理等面板型调用用。
    // 底边锚定状态栏分割线 STATUS_BAR_Y 而非 baseY+67(=STATUS_Y,随字号浮动):
    // 16pt 时 STATUS_Y=282 压过分割线(候选行贴住状态栏),28pt 时 STATUS_Y=270
    // 偏高浪费正文空间;锚定后所有有状态栏页面使用同一组行位
    int codeBase, sepY, candBase;
    if (anchorBottom) {
        int bottom = STATUS_BAR_Y;
        candBase = bottom - g_font.descent() - 3;
        sepY = bottom - (2 * FONT_H - g_font.ascent()) - 4;
        codeBase = sepY - 7;
    } else {
        codeBase = baseY + 4 + g_font.ascent();
        sepY = baseY + FONT_H + 4;
        candBase = baseY + FONT_H + 8 + g_font.ascent();
    }

    // 白底清出候选条区域;anchorBottom 清到分割线为止,不抹掉状态栏
    u8g2_SetDrawColor(g_u8g2, 1);
    int panelBottom = anchorBottom ? STATUS_BAR_Y : SCREEN_H;
    u8g2_DrawBox(g_u8g2, 0, baseY, SCREEN_W,
                 panelBottom - baseY);
    u8g2_SetDrawColor(g_u8g2, 1);

    int tw = g_font.textWidth(pageInfo);
    int pw = tw + 8;
    int px = SCREEN_W - pw - 4;
    code = fitTextWidth(code, px - 12);
    int cw = g_font.textWidth(code.c_str()) + 8;
    u8g2_DrawBox(g_u8g2, 4, codeBase - g_font.ascent(), cw, FONT_H);
    u8g2_SetDrawColor(g_u8g2, 0);
    g_font.drawText(4, codeBase, code.c_str(), false);
    u8g2_SetDrawColor(g_u8g2, 1);

    u8g2_DrawBox(g_u8g2, px, codeBase - g_font.ascent(), pw, FONT_H);
    u8g2_SetDrawColor(g_u8g2, 0);
    g_font.drawText(px + 4, codeBase, pageInfo, false);
    u8g2_SetDrawColor(g_u8g2, 1);

    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawHLine(g_u8g2, 0, sepY, SCREEN_W);
    u8g2_SetDrawColor(g_u8g2, 1);

    int hl = g_ime.highlightIdx();
    int x = 4;
    // 字母选字待选(候选模式下按了设置里的触发键): 序号画成 q. w. e. …，
    // 画什么就得按什么。只认前 9 条，第 10 条起字母表已用完，照旧画数字。
    // 功能键上屏开启时, 序号画成对应功能键的符号(如 L^.), 画什么就按什么。
    const bool funcCommit = g_ime.funcCommitEnabled();
    const char *selKeys = (!funcCommit && g_ime.letterSelectArmed())
                              ? IME::letterSelKeys() : nullptr;
    for (int i = 0; i < (int)cands.size(); i++) {
        char idx[16];
        const int slot = i % pageSize;
        if (funcCommit) snprintf(idx, sizeof(idx), "%s.", g_ime.funcCommitSymbol(slot).c_str());
        else if (selKeys && slot < 9) snprintf(idx, sizeof(idx), "%c.", selKeys[slot]);
        else snprintf(idx, sizeof(idx), "%d.", slot + 1);
        std::string prefix = std::string(" ") + idx;
        std::string part = prefix + cands[i];
        int partW = g_font.textWidth(part.c_str());
        int availW = SCREEN_W - x - 8;
        bool truncated = false;
        if (partW > availW) {
            std::string word = fitTextWidthMiddle(cands[i], availW - g_font.textWidth(prefix.c_str()));
            part = prefix + word;
            partW = g_font.textWidth(part.c_str());
            truncated = true;
        }
        if (partW <= 0 || x + partW + 8 > SCREEN_W) break;
        // 白底清出该段区域,高亮候选反白(黑底白字)
        u8g2_SetDrawColor(g_u8g2, 1);
        u8g2_DrawBox(g_u8g2, x, candBase - g_font.ascent(), partW, FONT_H);
        if (i == hl) {
            u8g2_SetDrawColor(g_u8g2, 0);
            u8g2_DrawBox(g_u8g2, x, candBase - g_font.ascent(), partW, FONT_H);
            u8g2_SetDrawColor(g_u8g2, 1);
        } else {
            u8g2_SetDrawColor(g_u8g2, 0);
        }
        g_font.drawText(x, candBase, part.c_str(), false);
        x += partW;
        if (truncated) break;
    }
    u8g2_SetDrawColor(g_u8g2, 1);
}

void drawIMEUIWithStatusBar() {
    drawIMEUI(imeStatusPanelTopY(), true);
}

void drawIMEUIFullscreen() {
    drawIMEUI(imeFullscreenPanelTopY(), false);
}

// ── UI Helpers ────────────────────────────────────────────────────────────
void ui_clear() {
    if (!g_u8g2) return;
    // 整屏填白。原来走 u8g2_DrawBox(0,0,400,300): u8g2 的 DrawBox 是**按行**循环
    // 调 DrawHVLine, 每行再逐像素写 —— 一共 400x300 = 12 万次读改写, 每次都要过一遍
    // 裁剪判断和缓冲地址计算。实测一次上屏就吃掉 ~45ms, 是每次按键最大的一笔固定
    // 开销(比正文绘制 + 整帧 SPI 加起来还多)。逐像素写还让缓冲走 PSRAM 时更糟,
    // 但即便缓冲在内部 RAM(见 main.cpp 的 prefer_psram=false)这里依旧是最大头。
    //
    // u8g2 的 mono 缓冲里"点亮"就是置位(高位在前, 1=亮), 所以"整屏填色=1"完全
    // 等价于把缓冲每个字节写 0xFF。一次连续 memset 取代 12 万次随机读改写。
    uint8_t *buf = u8g2_GetBufferPtr(g_u8g2);
    size_t size = u8g2_GetBufferSize(g_u8g2);
    if (buf != nullptr && size > 0) {
        memset(buf, 0xFF, size);
    } else {
        u8g2_SetDrawColor(g_u8g2, 1);
        u8g2_DrawBox(g_u8g2, 0, 0, SCREEN_W, SCREEN_H);
    }
    // 与原实现一致: 退出时把绘制色复位成 0(文字/位图都按"前景色"绘制)。
    u8g2_SetDrawColor(g_u8g2, 0);
}

// ── 夜间模式(黑底白字) ────────────────────────────────────────────────────
// 面板是单色 1bpp, 所有界面都按"白底黑字(缓冲里 1=白)"绘制。夜间模式不改
// 任何绘制代码, 只在整帧发送前往缓冲里逐字节取反: 白底变黑底、黑字变白字,
// 整屏自然相反。取反就地做、发完立即还原, 所以快照(s_frame_snapshot)和所有
// 绘制逻辑看到的始终是逻辑画面, 与是否夜间无关。
static bool s_night_mode = false;

void ui_set_night_mode(bool on) { s_night_mode = on; }
bool ui_night_mode() { return s_night_mode; }

static void ui_send_frame() {
    if (!g_u8g2) return;
    uint8_t *buf = u8g2_GetBufferPtr(g_u8g2);
    size_t size = u8g2_GetBufferSize(g_u8g2);
    if (s_night_mode && buf != nullptr && size > 0) {
        for (size_t i = 0; i < size; i++) buf[i] = (uint8_t)~buf[i];
        u8g2_SendBuffer(g_u8g2);
        for (size_t i = 0; i < size; i++) buf[i] = (uint8_t)~buf[i];
    } else {
        u8g2_SendBuffer(g_u8g2);
    }
}

// ── Idle refresh optimization ─────────────────────────────────────────────
// 空闲时屏幕内容逐字节不变(仅键盘输入/日期翻页/电量变化会改变内容),
// 通过快照对比跳过重复的 SPI 刷新。ST7305 是 GRAM 型控制器,图像可长期
// 保持,保留低频 KEEPALIVE_US 兜底以防 RLCD 残影。
static uint8_t *s_frame_snapshot = nullptr;
static int64_t s_last_send_us = 0;
static const int64_t KEEPALIVE_US = 5 * 1000000;  // 5s

void ui_commit() {
    if (!g_u8g2) return;

    uint8_t *buf = u8g2_GetBufferPtr(g_u8g2);
    size_t size = u8g2_GetBufferSize(g_u8g2);

    if (!s_frame_snapshot) {
        s_frame_snapshot = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_frame_snapshot) {
            ui_send_frame();  // 无快照时退回无条件发送
            return;
        }
        memcpy(s_frame_snapshot, buf, size);
        ui_send_frame();
        s_last_send_us = esp_timer_get_time();
        return;
    }

    int64_t now = esp_timer_get_time();
    if (memcmp(buf, s_frame_snapshot, size) != 0) {
        ui_send_frame();
        memcpy(s_frame_snapshot, buf, size);
        s_last_send_us = now;
    } else if (now - s_last_send_us >= KEEPALIVE_US) {
        ui_send_frame();
        s_last_send_us = now;
    }
}

// 丢弃快照,使下一次 ui_commit 无条件整屏发送。
// 用于 light sleep 唤醒后面板被复位、需要强制重绘的场景。
void ui_invalidate_snapshot() {
    if (s_frame_snapshot) {
        heap_caps_free(s_frame_snapshot);
        s_frame_snapshot = nullptr;
    }
    s_last_send_us = 0;
}

void ui_send_buffer() {
    if (!g_u8g2) return;
    ui_send_frame();
}

void ui_restore_snapshot() {
    if (!g_u8g2 || !s_frame_snapshot) return;
    memcpy(u8g2_GetBufferPtr(g_u8g2), s_frame_snapshot, u8g2_GetBufferSize(g_u8g2));
    ui_send_frame();
    s_last_send_us = esp_timer_get_time();
}

int ui_text_width(const char *text) { return g_font.textWidth(text); }

void ui_draw_text(int x, int y, const char *text, bool invert, bool bold) {
    if (invert) {
        int w = g_font.textWidth(text);
        int bh = g_font.lineHeight();
        int asc = g_font.ascent();
        u8g2_SetDrawColor(g_u8g2, 0);
        u8g2_DrawBox(g_u8g2, x, y - asc, w, bh);
        u8g2_SetDrawColor(g_u8g2, 1);
        g_font.drawText(x, y, text, false);
        u8g2_SetDrawColor(g_u8g2, 0);
    } else {
        g_font.drawText(x, y, text, invert);
    }
}

void ui_draw_text_centered(int y, const char *text, bool invert, bool bold) {
    int w = g_font.textWidth(text);
    int x = (SCREEN_W - w) / 2; if (x < 0) x = 0;
    if (invert) {
        int bh = g_font.lineHeight();
        int asc = g_font.ascent();
        u8g2_SetDrawColor(g_u8g2, 0);
        u8g2_DrawBox(g_u8g2, x, y - asc, w, bh);
        u8g2_SetDrawColor(g_u8g2, 1);
        g_font.drawText(x, y, text, false);
        u8g2_SetDrawColor(g_u8g2, 0);
    } else {
        g_font.drawText(x, y, text, invert);
    }
}

void ui_draw_status(const char *left, const char *right) {
    // 状态栏使用当前字号;编辑器的字号设置应同时影响正文和状态栏。
    int y = STATUS_BAR_Y;
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawHLine(g_u8g2, 0, y, SCREEN_W);
    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, 0, y + 1, SCREEN_W, FONT_H + 3);
    u8g2_SetDrawColor(g_u8g2, 0);
    // 文字在22px高的状态栏内垂直居中:22pt偏移0(与旧版一致),16pt下移3px
    int textY = y + 1 + (STATUS_BAR_H - g_font.lineHeight()) / 2 + g_font.ascent();
    if (left) g_font.drawText(4, textY, left, false);
    if (right) {
        int rw = g_font.textWidth(right);
        g_font.drawText(SCREEN_W - rw - 4, textY, right, false);
    }
    u8g2_SetDrawColor(g_u8g2, 1);
}

void ui_show_message_centered(const char *msg) {
    // 先清屏,确保消息框是不透明对话框而不是盖在旧画面上
    ui_clear();
    int mw = g_font.textWidth(msg);
    int mx = (SCREEN_W - mw) / 2 - 8; if (mx < 0) mx = 0;
    int my = (SCREEN_H - FONT_H - 28) / 2 + 28;
    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, mx, my, mw + 16, FONT_H + 8);
    u8g2_SetDrawColor(g_u8g2, 0);
    g_font.drawText(mx + 8, my + 4, msg, false);
    ui_commit();
}

void ui_show_floating_message(const char *msg, int duration_ms) {
    if (!g_u8g2 || !msg || !*msg) return;
    uint8_t *buf = u8g2_GetBufferPtr(g_u8g2);
    size_t size = u8g2_GetBufferSize(g_u8g2);
    // 没有可用的已提交画面时退回整屏提示, 避免浮层盖在未知缓冲上且无法还原。
    if (!s_frame_snapshot || size == 0) {
        ui_show_message_centered(msg);
        if (duration_ms > 0) vTaskDelay(pdMS_TO_TICKS(duration_ms));
        return;
    }
    // 底层用最近一次提交的画面, 不清屏; 画完只发送缓冲, 不更新快照。
    memcpy(buf, s_frame_snapshot, size);
    int tw = g_font.textWidth(msg);
    int bw = tw + 32;
    if (bw > SCREEN_W - 16) bw = SCREEN_W - 16;
    int bh = g_font.lineHeight() + 22;
    int bx = (SCREEN_W - bw) / 2;
    int by = (SCREEN_H - bh) / 2 - 10;
    if (by < 0) by = 0;
    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, bx, by, bw, bh);
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawFrame(g_u8g2, bx, by, bw, bh);
    g_font.drawText(bx + 16, by + 11 + g_font.ascent(), msg, false);
    u8g2_SetDrawColor(g_u8g2, 1);
    ui_send_frame();
    if (duration_ms > 0) vTaskDelay(pdMS_TO_TICKS(duration_ms));
    memcpy(buf, s_frame_snapshot, size);
    ui_send_frame();
    s_last_send_us = esp_timer_get_time();
}

// ── WiFi helper functions ────────────────────────────────────────────────
bool ensure_wifi_connected() {
    if (g_wifi.isConnected()) return true;

    std::string ssid = g_settings.wifiSsid();
    std::string pass = g_settings.wifiPassword();
    if (ssid.empty()) return false;

    g_wifi.begin();
    if (!g_wifi.connect(ssid.c_str(), pass.c_str())) {
        return false;
    }

    for (int i = 0; i < 100; i++) {
        if (g_wifi.isConnected()) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

void restore_wifi_state(bool wasConnected) {
    if (!wasConnected) {
        g_wifi.disconnect();
    }
}

// ── Word/body helpers ────────────────────────────────────────────────────
int countVisibleChars(const std::string &text) {
    int count = 0;
    for (size_t i = 0; i < text.length();) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x80) {
            if (c > 0x20 && c < 0x7F) count++;
            i++;
        } else {
            count++;
            if ((c & 0xE0) == 0xC0) i += 2;
            else if ((c & 0xF0) == 0xE0) i += 3;
            else if ((c & 0xF8) == 0xF0) i += 4;
            else i++;
        }
    }
    return count;
}

std::string extractBody(const std::string &content) {
    if (content.empty()) return "";
    std::string result;
    size_t pos = 0;
    bool inMeta = true;
    while (pos < content.length()) {
        size_t nl = content.find('\n', pos);
        std::string line = (nl == std::string::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        if (inMeta) {
            std::string t = line;
            size_t f = t.find_first_not_of(" \t\r");
            if (f != std::string::npos) t = t.substr(f);
            if (t.empty() || t.find("日期:")==0 || t.find("字数:")==0 || t.find("提示词:")==0 || t=="自由写作") {}
            else { inMeta = false; if (!result.empty()) result += "\n"; result += line; }
        } else { if (!result.empty()) result += "\n"; result += line; }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return result;
}
