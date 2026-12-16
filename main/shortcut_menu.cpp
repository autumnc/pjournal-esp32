// 编辑器 Win 快捷菜单：单按左 Win 弹出，列出「快捷键 + 功能」。
//
// 绘制方式与剪贴板菜单一致：打开时把当前整帧复制到 PSRAM 作为底板，每次
// 重绘先恢复底板再画不透明面板，用 ui_send_buffer() 发送（不更新 ui_commit
// 的快照），关闭后编辑器按需重绘。
//
// 内存：底板只在 PSRAM 分配一次（约 15 KB），之后复用；**不回落内部 RAM**，
// 分配失败就不弹菜单，避免挤占最紧张的内部 RAM。菜单项是固定大小静态数组，
// 没有任何动态容器；查询接口只返回 bool，不复制正文。

#include "shortcut_menu.h"

#include "font_renderer.h"
#include "ime/IME.h"
#include "pjournal_app.h"
#include "screen_editor.h"
#include "settings_manager.h"
#include "ui_helpers.h"

#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include "u8g2.h"

extern u8g2_t *g_u8g2;

static const char *TAG = "ShortcutMenu";

struct MenuItem {
    ShortcutMenuAction action;
    const char *label;
    const char *shortcut;
};

static bool s_active = false;
static int s_sel = 0;
static int s_scroll = 0;             // 列表首项下标(放不下时滚动)
static int s_count = 0;
static MenuItem s_items[16];         // 条件项全开时 15 项, 留 1 项余量
static uint8_t *s_base = nullptr;   // PSRAM 整帧底板
static size_t s_baseSize = 0;

static const int kMenuW = 340;
static const char *s_title = "快捷菜单";

static void addItem(ShortcutMenuAction action, const char *label, const char *shortcut) {
    if (s_count >= (int)(sizeof(s_items) / sizeof(s_items[0]))) return;
    s_items[s_count].action = action;
    s_items[s_count].label = label;
    s_items[s_count].shortcut = shortcut;
    s_count++;
}

// 按当前模式构建可见项（打开时快照，菜单期间不再变化）。
static void buildItems() {
    s_count = 0;
    // 有选区时左 Win 弹出编辑菜单(对齐 pjournal-lvgl)，否则是快捷功能菜单。
    if (app_editor_has_selection()) {
        s_title = "编辑菜单";
        addItem(ShortcutMenuAction::Bold, "粗体", "Ctrl+B");
        addItem(ShortcutMenuAction::Italic, "斜体", "Ctrl+I");
        addItem(ShortcutMenuAction::Underline, "下划线", "Ctrl+U");
        addItem(ShortcutMenuAction::Highlight, "高亮", "Ctrl+H");
        addItem(ShortcutMenuAction::Code, "代码", "Ctrl+@");
        addItem(ShortcutMenuAction::Strike, "删除线", "Ctrl+^");
        addItem(ShortcutMenuAction::Link, "链接", "Ctrl+L");
        addItem(ShortcutMenuAction::Cut, "剪切", "Ctrl+X");
        addItem(ShortcutMenuAction::Copy, "复制", "Ctrl+C");
        addItem(ShortcutMenuAction::Paste, "粘贴", "Ctrl+V");
        addItem(ShortcutMenuAction::SelectAll, "全选", "Ctrl+A");
        return;
    }
    s_title = "快捷菜单";
    addItem(ShortcutMenuAction::Save, "保存", "Ctrl+S");
    addItem(ShortcutMenuAction::Clipboard, "剪贴板", "Alt+V");
    addItem(ShortcutMenuAction::Inspiration, "灵感", "Alt+I");
    addItem(ShortcutMenuAction::Flomo, "发送到 Flomo", "Ctrl+F");
    addItem(ShortcutMenuAction::Search, "查找/替换", "Ctrl+/");
    addItem(ShortcutMenuAction::Outline, "大纲目录", "Alt+O");
    addItem(ShortcutMenuAction::MarkdownToggle,
            g_settings.markdownRender() ? "Markdown渲染 开" : "Markdown渲染 关",
            "Ctrl+M");

    // 模板日记：按 Ctrl+W 取当前天气填入正文的 {{weather}}。
    if (app_editor_template_journal()) {
        addItem(ShortcutMenuAction::Weather, "获取天气", "Ctrl+W");
    }

    // 版本历史只在开启且是日记/灵感会话时可用（快捷编辑/文件编辑里 Ctrl+Y
    // 是切换文件）。
    if (g_settings.versionHistory() && !app_editor_in_quick_file_session() &&
        !app_editor_in_file_edit_session()) {
        addItem(ShortcutMenuAction::History, "版本历史", "Ctrl+Y");
    }

    if (app_editor_prompt_mode()) {
        addItem(ShortcutMenuAction::Prompt, "AI 提示词", "Ctrl+P");
    }

    // 有选区润色选区，否则润色全文；空文档不显示。
    if (app_editor_has_selection()) {
        addItem(ShortcutMenuAction::PolishSelection, "AI 润色", "Ctrl+O");
    } else if (!app_editor_is_empty()) {
        addItem(ShortcutMenuAction::PolishAll, "AI 润色", "BOOT x2");
    }

    if (app_editor_in_file_edit_session()) {
        addItem(ShortcutMenuAction::FileManager, "文件管理器", "Ctrl+E");
    }

    addItem(ShortcutMenuAction::Voice, "语音听写", "USER x2");
    addItem(ShortcutMenuAction::Help, "帮助", "Ctrl+?");
    addItem(ShortcutMenuAction::Exit, "退出", "Ctrl+Q");
}

static void drawMenu() {
    if (!g_u8g2 || !s_base || s_count <= 0) return;

    const int prevSize = g_font.fontSize();
    g_font.setSize(18);
    const int asc = g_font.ascent();
    const int rowH = g_font.lineHeight() + 2;
    const int pad = 6;
    const int titleRowH = rowH + 2;
    const int hintRowH = rowH + 3;   // 提示行整体比普通行低 3px，框底随之外扩

    // 条件项全开时 15 项放不进一屏: 固定标题/提示行, 中间列表滚动。
    const int boxW = kMenuW;
    const int maxBoxH = SCREEN_H - 8;
    const int fixedH = pad * 2 + titleRowH + hintRowH;
    int maxRows = (maxBoxH - fixedH) / rowH;
    if (maxRows < 1) maxRows = 1;
    const int visible = s_count < maxRows ? s_count : maxRows;
    const int boxH = fixedH + visible * rowH;
    const int boxX = (SCREEN_W - boxW) / 2;
    int boxY = (SCREEN_H - boxH) / 2;
    if (boxY < 0) boxY = 0;
    const int innerX = boxX + pad;
    const int innerW = boxW - 2 * pad;

    // 快捷键列宽按最长的一条算，功能列起点随之对齐。
    int scW = 0;
    for (int i = 0; i < s_count; i++) {
        const int w = g_font.textWidth(s_items[i].shortcut);
        if (w > scW) scW = w;
    }
    const int labelX = innerX + 8 + scW + 14;

    if (s_sel < 0) s_sel = 0;
    if (s_sel >= s_count) s_sel = s_count - 1;
    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + visible) s_scroll = s_sel - visible + 1;
    if (s_scroll > s_count - visible) s_scroll = s_count - visible;
    if (s_scroll < 0) s_scroll = 0;

    // 恢复底板，再在上面画不透明面板。
    memcpy(u8g2_GetBufferPtr(g_u8g2), s_base, s_baseSize);
    u8g2_SetDrawColor(g_u8g2, 1);
    u8g2_DrawBox(g_u8g2, boxX, boxY, boxW, boxH);
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawFrame(g_u8g2, boxX, boxY, boxW, boxH);

    g_font.drawText(innerX, boxY + pad + asc + 2, s_title);
    u8g2_DrawHLine(g_u8g2, innerX, boxY + pad + titleRowH - 2, innerW);

    const int listY = boxY + pad + titleRowH;
    for (int row = 0; row < visible; row++) {
        const int i = s_scroll + row;
        if (i >= s_count) break;
        const int rowTop = listY + row * rowH;
        const bool sel = (i == s_sel);
        u8g2_SetDrawColor(g_u8g2, 0);
        if (sel) {
            u8g2_DrawBox(g_u8g2, innerX, rowTop, innerW, rowH);
            u8g2_SetDrawColor(g_u8g2, 1);
        }
        const int ty = rowTop + 1 + asc;
        g_font.drawText(innerX + 4, ty, s_items[i].shortcut);
        g_font.drawText(labelX, ty, s_items[i].label);
        if (sel) u8g2_SetDrawColor(g_u8g2, 0);
    }

    // 列表放不下时右侧画滚动条,提示还有被裁掉的项。
    if (s_count > visible) {
        const int trackX = boxX + boxW - 7;
        const int trackY = listY + 2;
        const int trackH = visible * rowH - 4;
        u8g2_SetDrawColor(g_u8g2, 0);
        u8g2_DrawFrame(g_u8g2, trackX, trackY, 3, trackH);
        int thumbH = trackH * visible / s_count;
        if (thumbH < 8) thumbH = 8;
        if (thumbH > trackH) thumbH = trackH;
        int thumbY = trackY;
        if (s_count > visible && trackH > thumbH)
            thumbY += (trackH - thumbH) * s_scroll / (s_count - visible);
        u8g2_DrawBox(g_u8g2, trackX + 1, thumbY, 1, thumbH);
    }

    // 选择/执行/关闭提示行上方画一条横线，与菜单列表分开。
    u8g2_SetDrawColor(g_u8g2, 0);
    u8g2_DrawHLine(g_u8g2, innerX, listY + visible * rowH + 1, innerW);

    const char *hint = "↑↓ 选择  Enter 执行  Esc 关闭";
    const int hintY = boxY + boxH - pad - g_font.descent() - 2;
    g_font.drawText(boxX + (boxW - g_font.textWidth(hint)) / 2, hintY, hint);

    g_font.setSize(prevSize);
    ui_send_buffer();
}

bool shortcut_menu_active() { return s_active; }

bool shortcut_menu_open() {
    if (s_active) return true;
    if (!g_u8g2) return false;

    const size_t size = u8g2_GetBufferSize(g_u8g2);
    if (size == 0) return false;

    if (!s_base) {
        // 只允许 PSRAM：内部 RAM 是最紧的资源，宁可没有菜单。
        s_base = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_base) {
            ESP_LOGE(TAG, "PSRAM frame copy alloc failed (%u bytes), menu unavailable",
                     (unsigned)size);
            return false;
        }
        s_baseSize = size;
    } else if (s_baseSize != size) {
        return false;  // 缓冲区尺寸变化不应发生；保守放弃
    }

    memcpy(s_base, u8g2_GetBufferPtr(g_u8g2), size);
    g_ime.cancelComposition();  // 只丢未上屏的拼音组合，保留输入法开关状态
    buildItems();
    s_sel = 0;
    s_scroll = 0;
    s_active = true;
    drawMenu();
    return true;
}

void shortcut_menu_close(bool restore) {
    if (!s_active) return;
    s_active = false;
    if (restore && s_base && g_u8g2 && s_baseSize == u8g2_GetBufferSize(g_u8g2)) {
        memcpy(u8g2_GetBufferPtr(g_u8g2), s_base, s_baseSize);
        ui_send_buffer();
    }
    // 让编辑器下个空闲节拍重绘：既清掉打开时取消输入法组合留下的候选条
    // 残影，也保证面板下面的画面是最新的。
    screen_editor_reset_drawn();
}

ShortcutMenuAction shortcut_menu_handle(int key) {
    if (!s_active) return ShortcutMenuAction::None;

    if (key == KEY_UP || key == 'k') {
        if (s_sel > 0) s_sel--;
        drawMenu();
        return ShortcutMenuAction::None;
    }
    if (key == KEY_DOWN || key == 'j') {
        if (s_sel + 1 < s_count) s_sel++;
        drawMenu();
        return ShortcutMenuAction::None;
    }
    if (key == 0x1B || key == 'q' || key == 'Q' || key == KEY_MOD_TAP_LGUI) {
        shortcut_menu_close(true);
        return ShortcutMenuAction::None;
    }
    if (key == 0x0A || key == 0x0D) {
        ShortcutMenuAction act = ShortcutMenuAction::None;
        if (s_sel >= 0 && s_sel < s_count) act = s_items[s_sel].action;
        shortcut_menu_close(true);
        return act;
    }
    // 其余按键吞掉，避免菜单开着时触发底层界面的快捷键。
    return ShortcutMenuAction::None;
}
