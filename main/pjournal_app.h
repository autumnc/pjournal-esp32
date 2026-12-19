#pragma once

#include <string>
#include "ui_helpers.h"

// App state enumeration
enum AppState {
    APP_MAIN,
    APP_EDITOR,
    APP_BROWSER,
    APP_VIEWER,
    APP_HISTORY,
    APP_SETTINGS,
    APP_PROMPT_SEL,
    APP_SYNC_WEBDAV,
    APP_SYNC_SEND_FLOMO,
    APP_BT_MANAGE,
    APP_FILE_MANAGER,
    APP_GTD,
    APP_OUTLINE,
    APP_INSPIRATION,
    APP_FLOMO,
    APP_VOICE,
    APP_POLISH,
    APP_POLISH_PROMPT,
    APP_USB_MSC,
    APP_HELP,
    APP_QUIT,
};

// Screen context passed between screens
struct ScreenContext {
    AppState nextState = APP_MAIN;
    std::string selectedEntry;    // for viewer
    std::string promptText;       // for editor
    bool promptMode = false;      // true = prompt writing, false = free writing
    std::string editorTitle;      // optional editor status title override
    std::string editContent;      // body text to load into editor (from browser)
    bool editCursorFirstLineEnd = false; // true = 光标落在第一行行末（模板日记）
    bool templateJournal = false;   // true = template journal session (enables weather fill)
    std::string editFilename;     // original filename when editing existing entry
    std::string statusMessage;    // one-shot status message to show
    int statusDuration = 0;       // ticks to show status message
    AppState prevState = APP_MAIN;
};

// Arrow key codes (must match bt_keyboard.cpp)
#define KEY_UP      0x80
#define KEY_DOWN    0x81
#define KEY_LEFT    0x82
#define KEY_RIGHT   0x83
#define KEY_IME_TOGGLE 0x84
#define KEY_CTRL_ENTER 0x85
#define KEY_SHIFT_UP    0x86
#define KEY_SHIFT_DOWN  0x87
#define KEY_SHIFT_LEFT  0x88
#define KEY_SHIFT_RIGHT 0x89
#define KEY_CTRL_I      0x8A
#define KEY_FULLWIDTH_TOGGLE 0x8B
#define KEY_TRAD_TOGGLE 0x8C
#define KEY_LSHIFT_TAP 0x8D
#define KEY_RSHIFT_TAP 0xA8  // 右Shift 单击事件(功能键上屏用)
#define KEY_HOME       0x8E
#define KEY_END        0x8F
#define KEY_PAGE_UP    0xA0
#define KEY_PAGE_DOWN  0xA1
#define KEY_SEARCH     0xA2
#define KEY_HELP       0xA3
#define KEY_REDO       0xA4
#define KEY_WIN_V      0xA5
#define KEY_MD_TOGGLE  0xA6  // Ctrl+M → Markdown 实时渲染开关
#define KEY_TOC        0xA7  // Alt+O → 大纲目录(TOC)
#define KEY_UNORDERED_LIST 0x9A  // Ctrl+-:下一行插入无序列表
#define KEY_ORDERED_LIST   0x9B  // Ctrl+0:插入有序列表
#define KEY_CTRL_H         0xAA  // Ctrl+H:选区高亮
#define KEY_ALT_I          0xAF  // Alt/GUI+I:打开灵感面板
#define KEY_INLINE_CODE    0xB6  // Ctrl+@:选中文字代码化
#define KEY_STRIKE         0xB7  // Ctrl+^:选中文字加删除线
#define KEY_ALT_Z          0xB8  // Alt/GUI+Z:折叠/展开当前标题
#define KEY_HEADING_BASE   0xBA  // Ctrl+1..6:当前行设为 1..6 级标题
// 字母选字触发键里修饰键的"单击"事件(左/右 Ctrl/Win/Alt)。Tab 走 0x09。
// 必须与 bt_keyboard.cpp 的同名宏一致。
#define KEY_MOD_TAP_LCTRL 0xB0
#define KEY_MOD_TAP_LGUI  0xB1
#define KEY_MOD_TAP_LALT  0xB2
#define KEY_MOD_TAP_RALT  0xB3
#define KEY_MOD_TAP_RGUI  0xB4
#define KEY_MOD_TAP_RCTRL 0xB5
// F1-F10 → 快捷编辑文件切换 (0x90-0x99): F1→1.txt … F9→9.txt, F10→0.txt
#define KEY_FILE_BASE 0x90

// Screen entry points (screens that remain in pjournal_app.cpp)
void screen_main_init();
AppState screen_main_handle(int key, ScreenContext &ctx);

void screen_browser_init();
AppState screen_browser_handle(int key, ScreenContext &ctx);

void screen_viewer_init(const std::string &filename);
AppState screen_viewer_handle(int key, ScreenContext &ctx);

void screen_history_init(const std::string &filename, AppState returnTo);
AppState screen_history_handle(int key, ScreenContext &ctx);

// GTD / Outline screens
void screen_gtd_init();
AppState screen_gtd_handle(int key, ScreenContext &ctx);

void screen_outline_init();
AppState screen_outline_handle(int key, ScreenContext &ctx);

// Inspiration screen
void screen_inspiration_init(AppState returnTo, AppState editorReturnTo);
AppState screen_inspiration_handle(int key, ScreenContext &ctx);
// 剪贴板历史菜单粘贴入口（关键词/搜索框）
bool screen_inspiration_paste_text(const std::string &text);

// Voice dictation screen
void screen_voice_init();
AppState screen_voice_handle(int key, ScreenContext &ctx);

// Flomo send text (set by browser/viewer before entering APP_SYNC_SEND_FLOMO)
extern std::string g_flomoPendingText;
extern AppState g_flomoReturnTo;
