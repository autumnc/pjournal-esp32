#include "IME.h"
#include "yong_pinyin.h"
#include "seg_table.h"
#include "trad_table.h"
#include "kaomoji_table.h"
#include "settings_manager.h"
#include "pjournal_app.h"   // KEY_MOD_TAP_*(修饰键单击, 字母选字触发键)
#include "safe_file.h"
#include "io_probe.h"
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <algorithm>
#include <ctime>
#include <cstdlib>
#include <atomic>
#include <new>
#include <unordered_map>
#include <esp_log.h>
#include <esp_timer.h>
#include <sys/stat.h>
#include <unistd.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

static const char *IME_TAG = "IME";
static const int64_t IME_PERF_SLOW_US = 12000;

#if PJOURNAL_IME_PERF_LOG
#define IME_PERF_NOW() esp_timer_get_time()
#else
#define IME_PERF_NOW() 0
#endif

// 用户词典持久化到 SD 卡(与设置同目录)。NVS 分区仅 24KB 且写入失败会静默
// 丢失/启动时整区擦除,改用 SD 文件后容量无上限,重启与重刷固件均保留。
static const char *USERDICT_DYNAMIC_PATH = "/sdcard/settings/userdict.txt";
static const char *USERDICT_FIXED_PATH = "/sdcard/settings/userdict_fixed.txt";
static const char *USERPREDICT_PATH = "/sdcard/settings/userpredict.txt";
static const char *USERPREDICT_REJECT_PATH = "/sdcard/settings/userpredict_reject.txt";
static const char *ENGLISHDICT_PATH = "/sdcard/settings/englishdict.txt";
static const char *USERDICT_JOURNAL_SUFFIX = ".journal";
static const size_t USERDICT_FIXED_LIMIT = 1000;
static const size_t USERDICT_DYNAMIC_LIMIT = 5000;
static const size_t USERPREDICT_LIMIT = 2000;
static const size_t USERPREDICT_REJECT_LIMIT = 1000;

// 用户词表的"压紧水位线": 表满之后不要每来一条新词就压一次。
//
// 原先的写法是 `if (size >= LIMIT) { compactUserEntries(size -> LIMIT); pop_back(); }`
// 然后 push —— 于是表被**钉死**在 LIMIT 上, 之后**每一条新词**都触发一次
// stable_sort(整表) + 索引整体重建, 实测 ~30ms。后果:
//   · learnPredictPairs 一次上屏最多学 12 个词对 → 单次上屏 400ms(实测 418/841ms);
//   · 启动时 loadUserDictJournal 逐行合并 journal → 首次激活输入法卡 6.8 秒(实测)。
// 留 25% 余量后, 压紧每 500 条才发生一次, 摊到每条是亚毫秒级; 代价是表最多多存
// LIMIT/4 条(预测表 500 条 ≈ 几十 KB, 本来就在 PSRAM 里)。
static const size_t USERDICT_COMPACT_DIVISOR = 4;
static inline size_t userDictHighWater(size_t limit) {
    return limit + limit / USERDICT_COMPACT_DIVISOR;
}
static const size_t ENGLISHDICT_LIMIT = 10000;
static const int64_t USERDICT_DEFER_SAVE_US = 2000000;
static const int64_t USERDICT_JOURNAL_DEFER_US = PJOURNAL_IME_USERDICT_JOURNAL_DEFER_US;
static const size_t USERDICT_JOURNAL_BATCH_LIMIT = PJOURNAL_IME_USERDICT_JOURNAL_BATCH_LIMIT;
// 待写队列的兜底上限。按键路径不再落盘(见 flushUserDictSaves), 队列靠主循环空闲
// tick 排空, 这个上限只在"排不空"时兜底 —— 正常打字在两次 400ms 停顿之间积累不了
// 几十条提交, 所以它几乎不会触发。
//
// 值必须小: 每条 PendingJournalEntry 在内部堆上约 250~300 字节(path/code/word/
// initial 四个小 std::string 对象加各自的堆块), 而 SPIRAM_MALLOC_ALWAYSINTERNAL=2048
// 会把这些小块强制放在**内部 RAM**。内部 RAM 是本机最紧的资源, SDMMC 的 DMA 缓冲和
// 任务栈都只认它。之前这里放过 512, 按此估算最坏占 ~145KB; 更要命的是 SD 一旦写失败
// 队列就不再排空, 会把内部 RAM 持续占住, 反过来让 SD 更写不进去 —— 自锁。
static const size_t USERDICT_JOURNAL_MAX_PENDING = 32;
// 空闲落盘失败后的退避时长。为什么必须有: SD 写失败(内部 RAM 干了 → SDMMC 的 DMA
// 缓冲分配不出来)时 saveUserDictFile 不会清 dirty, 于是下一个空闲 tick(200ms 后)
// 又会重试 4 次注定失败的 fopen —— 每一次 fopen 都要分配 FILE 结构体和一把递归锁。
// 日志里的崩溃正是这一串重试里的一次 fopen: 内存耗尽 → lock_init_generic 失败 →
// newlib 直接 abort()。失败后拉长间隔, 既省内存也避免把 OOM 升级成重启。
static const int64_t USERDICT_IDLE_RETRY_BACKOFF_US = 10 * 1000000LL;
static const int IME_SCORE_EXACT_CODE = 100000;
static const int IME_SCORE_USER_COUNT_CAP = 2000;
static const int IME_SCORE_USER_COUNT_WEIGHT = 8;
static const int IME_SCORE_PREFIX_BASE = 64;
static const int IME_SCORE_CODE_MATCH_UNIT = 1000;
static const int IME_SCORE_PHRASE_OVERMATCH_UNIT = 1200;
static const int IME_SCORE_PHRASE_OVERMATCH_CAP = 8000;
static const int IME_SCORE_SYLLABLE_BASE = 64;
static const int IME_SCORE_SYLLABLE_DISTANCE_UNIT = 16;
static const int IME_SCORE_MULTI_CHAR_BONUS = 8;
static const int IME_MATURE_LONG_PHRASE_MIN = 6;
static const int IME_MATURE_VERY_LONG_PHRASE_MIN = 8;
static const int IME_MATURE_LONG_PHRASE_NUM = 3;
static const int IME_MATURE_LONG_PHRASE_DEN = 5;
static const int IME_INITIAL_SCORE_BASE = 80;
static const int IME_INITIAL_SCORE_OVERMATCH_UNIT = 16;
static const int IME_INITIAL_SCORE_CHAR_DISTANCE_UNIT = 20;
static const int IME_INITIAL_SCORE_LENGTH_MATCH_BONUS = 5000;
static const int IME_INITIAL_SCORE_COMPACT_BONUS = 500;
static const int IME_INITIAL_SCORE_LONG_OVERMATCH_UNIT = 900;
static const int IME_INITIAL_SCORE_LONG_OVERMATCH_CAP = 6000;
static const int IME_INITIAL_MATURE_LONG_MIN = 4;
static const int IME_INITIAL_MATURE_VERY_LONG_MIN = 5;
static const int IME_INITIAL_MATURE_NUM = 2;
static const int IME_INITIAL_MATURE_DEN = 3;
static const int IME_KEY_UP = 0x80;
static const int IME_KEY_DOWN = 0x81;
static const int IME_KEY_LEFT = 0x82;
static const int IME_KEY_RIGHT = 0x83;
// 短码(2 字母纯辅音)预算只有 12, 单字展开一旦填满就没有槽位留给精选简码词组
// (Phase 4c)和词典简码(Phase 6)。给这两个阶段预留几个槽位, 保证简码可达。
static const size_t IME_SHORTCUT_RESERVE = 3;
// 单字候选的搭配加分。词典按词频存储, 所以用扫描位置当词频先验(每位置 1000 分),
// 让加分表现为"前移几个位次"而不是"直接翻盘"; 上限压到 3 个位次, 避免一次偶然
// 学习就把常用字挤出首屏。
static const int IME_SINGLE_PRIOR_STEP = 1000;
static const int IME_SINGLE_CTX_BOOST_CAP = 3000;
// 整句覆盖(词图 beam search)。长全拼串在词库里没有整串条目, 前面的相位只会给出首音节
// 的单字(Phase 8 逐字匹配一定能把首字母那几个码填满), 所以整句候选不能是"兜底追加",
// 必须排在所有相位之前才有机会出现在首屏。
static const int IME_SENTENCE_MIN_LEN = 6;
// 上限按"整句全拼"定, 典型的六到八字句子(shurufazhendehenhaoyong=23)要能覆盖到。
// 再长也只是让总扫描预算先耗完、后续位置收不到弧, 落回一个候选都不出, 不会出错。
static const int IME_SENTENCE_MAX_LEN = 24;
static const int IME_SENTENCE_BEAM = 8;
static const int IME_SENTENCE_RESULTS = 3;
// 每个起点的桶扫描上限。sh/zh 这类桶有 3000+ 组, 要走到 "jintian…"/"shuru…" 这种
// 靠后的前缀必须扫穿大半个桶, 截断太早会连一个词弧都收不到。
static const int IME_SENTENCE_BUCKET_SCAN = 3600;
// 整次 lookup 的组扫描总量上限, 兜住 16 个起点 × 大桶的最坏开销。
static const int IME_SENTENCE_TOTAL_SCAN = 8000;
static const int IME_SENTENCE_MIN_WORD_CODE_LEN = 2;
static const int IME_SENTENCE_WORD_ARCS = 3;    // 每个词条取词频最高的几个词
static const int IME_SENTENCE_SINGLE_ARCS = 2;  // 每个音节取最高频的几个单字
// 至少要四个音节才拼句。三个音节的输入在词库里基本都有现成的词("xiexieni"→谢谢你,
// "renminbi"→人民币), 而拼句在三个音节上经常切错("nihaoma"→你号码、"wanshanghao"→
// 玩上好), 排在首位反而是负收益。四个音节以上词库就几乎不出候选了(实测
// tahenhaokan/wodejiaxiang/nizaiganshenme 都没有词条), 追加只有好处。
static const int IME_SENTENCE_MIN_TOKENS = 4;
// 整句相位单独的低阈值探针: 它可能只有几毫秒, 达不到 12ms 的总阈值, 但那正是
// 需要盯着看的数字。
static const int IME_SENTENCE_PERF_LOG_US = 3000;
// 弧打分。词弧按字数给正分, 单字给负分(等于每条弧的固定罚项), 这样 DP 才不会把
// "xian" 拆成 "xi"+"an" 去多赚一条弧的分——没有弧罚项时它一定会这么拆。
static const int IME_SENTENCE_WORD_UNIT = 4000;
static const int IME_SENTENCE_ARC_PENALTY = 500;
static const int IME_SENTENCE_SINGLE = -400;
static const int IME_SENTENCE_RANK_WORD = 300;
static const int IME_SENTENCE_RANK_SINGLE = 60;
// 位置长度偏置。词库没有词频, 同分路径只能靠"尽量少切、长弧优先"来定序: Σcl 恒等于
// 整串长度, 但按位置加权后 Σ cl*(len-pos) 在同样条数下偏爱靠前的长弧(等价于最大化
// 最长匹配), 于是 "womenxianzaiqu" 选 我们+现在+去 而不是 我们+先+在+去。
static const int IME_SENTENCE_LEN_BIAS = 1;
// 只给整句首词的弧加搭配分(上文最该预测的就是下一句的起头), 且压得比单字那条更小:
// 首词选错会带偏整句, 所以不让一次偶发学习压过词库本身的词频。
static const int IME_SENTENCE_CTX_CAP = 1500;
// 词组前缀(组合)匹配。整串在词表里没有条目时, 前面的相位只能靠 Phase 8 逐字
// 匹配出首音节单字("womenxian" 只出 "我")。这里沿已输入码的音节边界, 把"能完整
// 消费前几个音节的词典词"作为候选, 候选消费到这个边界, 剩余码由 commit 的
// candContinue 继续查词("我们" + "现")。边界必须是完整音节, 否则 "mingtian…"
// 里的 "mingti" 会被当成 "命题"。
static const int IME_PARTIAL_WORD_ARCS = 3;  // 每个边界最多取几个词
static inline std::string str_trim(const std::string &s);
#if PJOURNAL_IME_FAST_LOOKUP
static const int IME_SEG_TABLE_MIN_LEN = 2;
static const int IME_PHRASE_PREFIX_MIN_LEN = 2;
static const int IME_USER_INITIAL_MIN_LEN = 2;
static const int IME_DICT_INITIAL_MIN_LEN = 2;
static const int IME_MAX_PHRASE_GROUP_SCAN = 900;
static const int IME_MAX_INITIAL_GROUP_SCAN = 700;
static const int IME_MAX_SHORT_INITIAL_GROUP_SCAN = 160;
static const int IME_MAX_MEDIUM_INITIAL_GROUP_SCAN = 360;
static const int IME_MAX_LONG_INITIAL_GROUP_SCAN = 220;
static const int IME_MAX_SHORTHAND_GROUP_SCAN = 900;
static const int IME_MAX_SINGLE_RECORD_SCAN = 120;
static const int IME_MAX_SHORT_CONSONANT_SINGLE_SCAN = 18;
static const int IME_MAX_PARTIAL_RECORD_SCAN = 180;
static const int IME_MAX_INITIAL_COLLECT = 72;
static const int IME_MAX_USER_FIXED_SCAN = 24;
static const int IME_MAX_USER_PREFIX_SCAN = 160;
static const int IME_MAX_USER_PHRASE_KEEP = 32;
static const size_t IME_FAST_CANDIDATE_LIMIT = 80;
static const size_t IME_SHORT_CONSONANT_CANDIDATE_LIMIT = 12;
static const size_t IME_PARTIAL_PINYIN_CANDIDATE_LIMIT = 12;
#else
static const int IME_SEG_TABLE_MIN_LEN = 1;
static const int IME_PHRASE_PREFIX_MIN_LEN = 1;
static const int IME_USER_INITIAL_MIN_LEN = 1;
static const int IME_DICT_INITIAL_MIN_LEN = 1;
static const int IME_MAX_PHRASE_GROUP_SCAN = 5000;
static const int IME_MAX_INITIAL_GROUP_SCAN = 60000;
static const int IME_MAX_SHORT_INITIAL_GROUP_SCAN = 60000;
static const int IME_MAX_MEDIUM_INITIAL_GROUP_SCAN = 60000;
static const int IME_MAX_LONG_INITIAL_GROUP_SCAN = 60000;
static const int IME_MAX_SHORTHAND_GROUP_SCAN = 60000;
static const int IME_MAX_SINGLE_RECORD_SCAN = 1000000;
static const int IME_MAX_SHORT_CONSONANT_SINGLE_SCAN = 1000000;
static const int IME_MAX_PARTIAL_RECORD_SCAN = 1000000;
static const int IME_MAX_INITIAL_COLLECT = 300;
static const int IME_MAX_USER_FIXED_SCAN = 5000;
static const int IME_MAX_USER_PREFIX_SCAN = 5000;
static const int IME_MAX_USER_PHRASE_KEEP = 300;
static const size_t IME_FAST_CANDIDATE_LIMIT = 300;
static const size_t IME_SHORT_CONSONANT_CANDIDATE_LIMIT = 300;
static const size_t IME_PARTIAL_PINYIN_CANDIDATE_LIMIT = 300;
#endif

static const char *BUILTIN_ENGLISH_WORDS[] = {
    "about", "after", "again", "also", "android", "api", "app", "apple",
    "backup", "because", "before", "between", "build", "cache", "calendar",
    "change", "cloud", "code", "commit", "config", "content", "context",
    "data", "debug", "device", "document", "editor", "email", "error",
    "event", "export", "feature", "file", "filter", "firmware", "flash",
    "format", "function", "github", "hello", "history", "image", "import",
    "input", "issue", "journal", "keyboard", "local", "manager", "markdown",
    "memory", "message", "network", "note", "openai", "output", "password",
    "plugin", "project", "prompt", "python", "release", "request", "screen",
    "search", "setting", "storage", "sync", "system", "task", "today",
    "token", "update", "upload", "user", "version", "voice", "wifi", "word",
    "work", "write", "espidf", "esp32", "freertos", "lvgl", "lvgl9", "wifi6"
};

struct BuiltinPredictEntry {
    const char *key;
    const char *candidates[9];
};

static const BuiltinPredictEntry BUILTIN_PREDICT[] = {
    {"我", {"们", "的", "也", "想", "是", "在", "会", "要", nullptr}},
    {"你", {"好", "们", "的", "也", "是", "在", "要", "看", nullptr}},
    {"他", {"们", "的", "也", "是", "在", "说", "会", "要", nullptr}},
    {"她", {"们", "的", "也", "是", "在", "说", "会", "要", nullptr}},
    {"它", {"们", "的", "是", "在", "会", "也", "有", "就", nullptr}},
    {"这", {"个", "样", "里", "些", "是", "种", "么", "次", nullptr}},
    {"那", {"个", "样", "里", "些", "是", "么", "种", "次", nullptr}},
    {"不", {"是", "会", "能", "要", "用", "知道", "过", "太", nullptr}},
    {"没", {"有", "事", "关系", "办法", "必要", "问题", "想到", "看到", nullptr}},
    {"有", {"点", "些", "时候", "一个", "没有", "可能", "什么", "问题", nullptr}},
    {"可", {"以", "能", "是", "爱", "惜", "见", "用", "怕", nullptr}},
    {"会", {"有", "不会", "觉得", "看到", "出现", "影响", "变成", "继续", nullptr}},
    {"想", {"到", "要", "了", "起来", "一下", "办法", "清楚", "知道", nullptr}},
    {"要", {"是", "不要", "把", "做", "看", "写", "用", "说", nullptr}},
    {"在", {"这里", "一起", "里面", "这个", "那边", "做", "看", "写", nullptr}},
    {"就", {"是", "会", "可以", "这样", "不用", "好了", "知道", "开始", nullptr}},
    {"都", {"是", "可以", "有", "没有", "会", "要", "在", "能", nullptr}},
    {"很", {"多", "好", "快", "难", "重要", "舒服", "清楚", "简单", nullptr}},
    {"太", {"多", "好了", "难", "晚", "快", "慢", "重要", "麻烦", nullptr}},
    {"好", {"的", "了", "像", "看", "用", "一点", "起来", "多", nullptr}},
    {"大", {"概", "家", "部分", "概是", "多数", "小", "概念", "量", nullptr}},
    {"小", {"心", "事", "时候", "朋友", "问题", "工具", "一点", "结", nullptr}},
    {"中", {"国", "文", "心", "午", "间", "断", "央", "年", nullptr}},
    {"国", {"内", "外", "家", "语", "际", "人", "民", "庆", nullptr}},
    {"今", {"天", "晚", "年", "后", "日", "早", "下午", "上午", nullptr}},
    {"明", {"天", "白", "年", "确", "显", "亮", "日", "早", nullptr}},
    {"昨", {"天", "晚", "日", "年", "夜", "天下午", "天晚上", "天上午", nullptr}},
    {"时", {"候", "间", "候", "刻", "常", "不时", "而", "差", nullptr}},
    {"日", {"记", "常", "期", "子", "程", "本", "后", "落", nullptr}},
    {"工", {"作", "具", "程", "资", "厂", "位", "人", "业", nullptr}},
    {"学", {"习", "校", "会", "生", "到", "术", "问", "院", nullptr}},
    {"写", {"下", "完", "一下", "出来", "进去", "好", "作", "入", nullptr}},
    {"看", {"看", "到", "一下", "起来", "见", "完", "过", "法", nullptr}},
    {"做", {"好", "完", "到", "一下", "出来", "法", "成", "过", nullptr}},
    {"用", {"来", "了", "一下", "起来", "户", "法", "得", "处", nullptr}},
    {"说", {"明", "了", "一下", "起来", "法", "到", "完", "不定", nullptr}},
    {"输", {"入", "出", "法", "错", "给", "送", "赢", "血", nullptr}},
    {"入", {"法", "口", "门", "手", "职", "睡", "选", "库", nullptr}},
    {"候", {"选", "补", "鸟", "车", "机", "诊", "审", "场", nullptr}},
    {"选", {"择", "项", "中", "候", "取", "词", "出", "举", nullptr}},
    {"词", {"组", "库", "语", "典", "频", "条", "汇", "义", nullptr}},
    {"字", {"符", "体", "词", "段", "节", "数", "幕", "形", nullptr}},
    {"功", {"能", "课", "夫", "耗", "率", "德", "效", "成", nullptr}},
    {"能", {"够", "不能", "力", "用", "看到", "实现", "支持", "继续", nullptr}},
    {"支", {"持", "付", "架", "线", "出", "撑", "配", "点", nullptr}},
    {"修", {"改", "复", "正", "饰", "订", "炼", "理", "行", nullptr}},
    {"优", {"化", "先", "点", "雅", "势", "秀", "惠", "良", nullptr}},
    {"问", {"题", "一下", "候", "问", "答", "号", "清楚", "出来", nullptr}},
    {"题", {"目", "外", "材", "库", "型", "解", "名", "意", nullptr}},
    {"拼", {"音", "写", "起来", "出来", "错", "一下", "读", "接", nullptr}},
    {"码", {"表", "字", "长", "本", "率", "序", "位", "元", nullptr}},
    {"固", {"件", "定", "化", "有", "态", "守", "执", "然", nullptr}},
    {"蓝", {"牙", "色", "图", "本", "屏", "牙键盘", "牙连接", "牙设备", nullptr}},
    {"键", {"盘", "入", "值", "位", "帽", "盘连接", "盘电量", "盘输入", nullptr}},
    {"屏", {"幕", "显", "保", "蔽", "幕显示", "幕刷新", "幕亮度", "幕内容", nullptr}},
    {"设", {"置", "备", "计", "定", "成", "为", "法", "想", nullptr}},
    {"同", {"步", "时", "意", "样", "步失败", "步完成", "步文件", "步数据", nullptr}},
    {"语", {"音", "句", "义", "文", "音输入", "音识别", "音转写", "音文件", nullptr}},
    {"识", {"别", "字", "破", "别结果", "别失败", "别文本", "别内容", nullptr}},
    {"刷", {"机", "新", "写", "卡", "机包", "机命令", "机失败", "机成功", nullptr}},
    {"启", {"动", "用", "发", "示", "动慢", "动界面", "动失败", "动完成", nullptr}},
    {"卡", {"顿", "住", "片", "死", "顿问题", "顿程度", "顿原因", "顿日志", nullptr}},
    {"日", {"记", "常", "期", "子", "程", "本", "后", "落", nullptr}},
    {"笔", {"记", "画", "者", "录", "记本", "记内容", "记文件", "记同步", nullptr}},
    {"灵", {"感", "活", "魂", "敏", "感记录", "感片段", "感整理", "感来源", nullptr}},
    {"大", {"概", "家", "纲", "部分", "多数", "小", "概念", "量", nullptr}},
    {"任", {"务", "何", "凭", "性", "务列表", "务管理", "务完成", "务同步", nullptr}},
    {"待", {"办", "会", "处理", "确定", "续", "命", "机", "选", nullptr}},
    {"保", {"存", "持", "护", "留", "证", "密", "险", "守", nullptr}},
    {"搜", {"索", "寻", "到", "一下", "索结果", "索内容", "索文件", "索词", nullptr}},
    {"输入", {"法", "方式", "模式", "内容", "文字", "拼音", "候选", "中文", nullptr}},
    {"输入法", {"设置", "候选", "词库", "联想", "模式", "优化", "卡顿", "拼音", nullptr}},
    {"候选", {"区", "词", "列表", "排序", "页面", "显示", "选择", "结果", nullptr}},
    {"词库", {"管理", "优化", "同步", "导入", "导出", "更新", "文件", "词条", nullptr}},
    {"联想", {"功能", "词库", "候选", "词", "效果", "设置", "优化", "触发", nullptr}},
    {"蓝牙", {"键盘", "连接", "设备", "电量", "管理", "配对", "断开", "重连", nullptr}},
    {"键盘", {"电量", "输入", "连接", "布局", "按键", "模式", "设备", "状态", nullptr}},
    {"屏幕", {"刷新", "显示", "亮度", "内容", "方向", "界面", "保护", "状态", nullptr}},
    {"语音", {"输入", "识别", "转写", "文件", "内容", "结果", "服务", "设置", nullptr}},
    {"笔记", {"同步", "内容", "文件", "管理", "列表", "搜索", "导出", "整理", nullptr}},
    {"任务", {"管理", "列表", "完成", "同步", "记录", "安排", "提醒", "状态", nullptr}},
    {"搜索", {"结果", "内容", "文件", "词", "页面", "历史", "范围", "匹配", nullptr}},
};

static int pinyinJoinedLength(const std::vector<ime::PinyinToken> &tokens) {
    int len = 0;
    for (auto &t : tokens) len += (int)t.text.length();
    return len;
}

static bool pinyinTokensMatchCodePrefix(const std::vector<ime::PinyinToken> &tokens,
                                        const char *code,
                                        int codeLen) {
    if (!code) return false;
    int pos = 0;
    for (auto &token : tokens) {
        int len = (int)token.text.length();
        if (pos + len > codeLen) return false;
        if (strncmp(code + pos, token.text.c_str(), len) != 0) return false;
        pos += len;
    }
    return true;
}

static bool pinyinSegmentsMatchText(const std::vector<ime::PinyinToken> &typed,
                                    const char *syllables) {
    if (typed.empty() || !syllables) return false;
    const char *p = syllables;
    for (size_t i = 0; i < typed.size(); i++) {
        while (*p == ' ') p++;
        if (*p == '\0') return false;
        const char *start = p;
        while (*p && *p != ' ') p++;
        size_t entryLen = (size_t)(p - start);
        if (typed[i].text.size() > entryLen) return false;
        if (strncmp(typed[i].text.c_str(), start, typed[i].text.size()) != 0)
            return false;
    }
    return true;
}

static bool syllableTextStartsWithSegments(const char *syllables,
                                           const std::vector<std::string> &segs) {
    if (!syllables || segs.empty()) return false;
    const char *p = syllables;
    for (size_t i = 0; i < segs.size(); i++) {
        while (*p == ' ') p++;
        if (*p == '\0') return false;
        const char *start = p;
        while (*p && *p != ' ') p++;
        size_t entryLen = (size_t)(p - start);
        if (segs[i].size() > entryLen) return false;
        if (strncmp(segs[i].c_str(), start, segs[i].size()) != 0)
            return false;
    }
    return true;
}

static int segPrefixKey(const char *code, int len) {
    if (!code || len < 1) return 26 * 26;
    int c0 = code[0] - 'a';
    if (c0 < 0 || c0 >= 26) return 26 * 26;
    if (len == 1) return c0 * 26;
    int c1 = code[1] - 'a';
    if (c1 < 0 || c1 >= 26) return 26 * 26;
    return c0 * 26 + c1;
}

static void addSegPrefixCandidates(std::vector<uint16_t> &indices,
                                   const uint16_t *order,
                                   const uint16_t *index,
                                   const char *code,
                                   int len) {
    int k = segPrefixKey(code, len);
    if (k >= 26 * 26) return;
    uint16_t lo = index[k];
    uint16_t hi = (len == 1) ? index[k + 26] : index[k + 1];
    for (uint16_t pos = lo; pos < hi; pos++) {
        uint16_t idx = order[pos];
        if (std::find(indices.begin(), indices.end(), idx) == indices.end())
            indices.push_back(idx);
    }
}

static void addUserPrefixIndexMatches(std::vector<uint16_t> &indices,
                                      const UserCodeIndex &index,
                                      const char *code,
                                      int len,
                                      int maxItems = 0) {
    int k = segPrefixKey(code, len);
    auto it = index.find(k);
    if (it == index.end()) return;
    for (uint16_t idx : it->second) {
        if (maxItems > 0 && (int)indices.size() >= maxItems) break;
        if (std::find(indices.begin(), indices.end(), idx) == indices.end())
            indices.push_back(idx);
    }
}

static std::string userPrefixKeyString(const char *code, int len) {
    if (!code || len < 3) return "";
    int n = std::min(len, 4);
    for (int i = 0; i < n; i++) {
        if (code[i] < 'a' || code[i] > 'z') return "";
    }
    return std::string(code, n);
}

static void addUserPrefixIndexMatches(std::vector<uint16_t> &indices,
                                      const UserPrefixIndex &index,
                                      const char *code,
                                      int len,
                                      int maxItems = 0) {
    std::string k = userPrefixKeyString(code, len);
    if (k.empty()) return;
    auto it = index.find(k);
    if (it == index.end()) return;
    for (uint16_t idx : it->second) {
        if (maxItems > 0 && (int)indices.size() >= maxItems) break;
        if (std::find(indices.begin(), indices.end(), idx) == indices.end())
            indices.push_back(idx);
    }
}

static void addUserLookupIndexMatches(std::vector<uint16_t> &indices,
                                      const UserCodeIndex &index,
                                      const UserPrefixIndex &prefixIndex,
                                      const char *code,
                                      int len,
                                      int maxItems = 0) {
    if (!code || len <= 0) return;
    if (len <= 2) {
        addUserPrefixIndexMatches(indices, index, code, len, maxItems);
        return;
    }
    addUserPrefixIndexMatches(indices, prefixIndex, code, len, maxItems);
}

static bool userLookupAliasPreciseEnough(const std::string &aliasCode, int typedLen) {
    if (aliasCode.empty()) return false;
    return (int)aliasCode.length() >= std::min(typedLen, 3);
}

static std::vector<std::string> splitSyllableText(const char *text) {
    std::vector<std::string> out;
    std::string cur;
    for (const char *p = text; *p; p++) {
        if (*p == ' ' || *p == '\'') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += *p;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static std::string pinyinInitialCodeCompat(const std::string &code) {
    std::string init = ime::PinyinEngine::initialCode(code);
    if (!init.empty()) return init;
    const char *wc = code.c_str();
    int cl = (int)code.length();
    char fallback[13]; int o = 0;
    for (int i = 0; i < cl && o < 12; ) {
        if (strchr("aeiouv", wc[i])) {
            while (i < cl && strchr("aeiouvngr", wc[i]) && o < 12)
                fallback[o++] = wc[i++];
            continue;
        }
        if (i + 1 < cl && (wc[i] == 'z' || wc[i] == 'c' || wc[i] == 's') && wc[i + 1] == 'h') {
            fallback[o++] = wc[i];
            fallback[o++] = wc[i + 1];
            i += 2;
        } else {
            fallback[o++] = wc[i++];
        }
        while (i < cl && strchr("aeiouv", wc[i])) i++;
        if (i < cl && strchr("ngr", wc[i])) {
            int j = i;
            while (j < cl && strchr("ngr", wc[j])) j++;
            if (j >= cl || !strchr("aeiouv", wc[j])) i = j;
        }
    }
    fallback[o] = 0;
    return fallback;
}

static bool pinyinInitialStartsWithCompat(const char *wc, int cl, const char *typed, int typedLen) {
    int o = 0;
    auto pushInit = [&](char ch) -> bool {
        if (o < typedLen && ch != typed[o]) return false;
        o++;
        return true;
    };
    for (int i = 0; i < cl && o < 12; ) {
        if (strchr("aeiouv", wc[i])) {
            while (i < cl && strchr("aeiouvngr", wc[i]) && o < 12) {
                if (!pushInit(wc[i++])) return false;
                if (o >= typedLen) return true;
            }
            continue;
        }
        if (i + 1 < cl && (wc[i] == 'z' || wc[i] == 'c' || wc[i] == 's') && wc[i + 1] == 'h') {
            if (!pushInit(wc[i])) return false;
            if (o >= typedLen) return true;
            if (!pushInit(wc[i + 1])) return false;
            i += 2;
        } else {
            if (!pushInit(wc[i++])) return false;
        }
        if (o >= typedLen) return true;
        while (i < cl && strchr("aeiouv", wc[i])) i++;
        if (i < cl && strchr("ngr", wc[i])) {
            int j = i;
            while (j < cl && strchr("ngr", wc[j])) j++;
            if (j >= cl || !strchr("aeiouv", wc[j])) i = j;
        }
    }
    return o >= typedLen;
}

static int userCandidateScore(const std::string &entryCode, int count, int typedLen) {
    int score = std::min(count, IME_SCORE_USER_COUNT_CAP) * IME_SCORE_USER_COUNT_WEIGHT;
    if ((int)entryCode.length() == typedLen) score += IME_SCORE_EXACT_CODE;
    else score += std::max(0, IME_SCORE_PREFIX_BASE - ((int)entryCode.length() - typedLen));
    return score;
}

static bool pinyinCodeEqualsAny(const std::string &matchedCode, const std::string &primaryCode,
                                const std::vector<std::string> &aliasCodes) {
    if (matchedCode == primaryCode) return true;
    for (auto &aliasCode : aliasCodes) {
        if (matchedCode == aliasCode) return true;
    }
    return false;
}

static int phraseCandidateScore(const std::string &word, int candLen, int typedLen, int syllableCount) {
    int score = std::min(candLen, typedLen) * IME_SCORE_CODE_MATCH_UNIT;
    if (candLen == typedLen) score += IME_SCORE_EXACT_CODE;
    else if (candLen > typedLen)
        score -= std::min(IME_SCORE_PHRASE_OVERMATCH_CAP,
                          (candLen - typedLen) * IME_SCORE_PHRASE_OVERMATCH_UNIT);
    int chars = (int)(word.length() / 3);
    if (syllableCount > 0)
        score += std::max(0, IME_SCORE_SYLLABLE_BASE -
                             std::abs(chars - syllableCount) * IME_SCORE_SYLLABLE_DISTANCE_UNIT);
    if (chars >= 2) score += IME_SCORE_MULTI_CHAR_BONUS;
    return score;
}

static bool phraseMatureForTyped(int fullCodeLen, int typedLen, int charCount) {
    if (typedLen >= fullCodeLen) return true;
    if (charCount <= 2) return typedLen >= 2;
    if (charCount == 3) return typedLen >= std::min(fullCodeLen, 4);
    if (charCount == 4) return typedLen >= std::min(fullCodeLen, 5);
    int minLen = IME_MATURE_LONG_PHRASE_MIN;
    if (charCount >= 7) minLen = IME_MATURE_VERY_LONG_PHRASE_MIN;
    int ratioLen = (fullCodeLen * IME_MATURE_LONG_PHRASE_NUM +
                    (IME_MATURE_LONG_PHRASE_DEN - 1)) / IME_MATURE_LONG_PHRASE_DEN;
    return typedLen >= std::min(fullCodeLen, std::max(minLen, ratioLen));
}

static bool initialPhraseMatureForTyped(int fullInitialLen, int typedLen, int charCount) {
    if (typedLen >= fullInitialLen) return true;
    if (charCount <= 3) return typedLen >= 2;
    if (charCount == 4) return typedLen >= 3;
    int minLen = charCount >= 7 ? IME_INITIAL_MATURE_VERY_LONG_MIN : IME_INITIAL_MATURE_LONG_MIN;
    int ratioLen = (fullInitialLen * IME_INITIAL_MATURE_NUM +
                    (IME_INITIAL_MATURE_DEN - 1)) / IME_INITIAL_MATURE_DEN;
    return typedLen >= std::min(fullInitialLen, std::max(minLen, ratioLen));
}

static int initialPhraseCandidateScoreFromLength(int initLen, int typedLen,
                                                 const std::string &word) {
    if (initLen < typedLen) return -1;
    int score = 0;
    if (initLen == typedLen) score += IME_SCORE_EXACT_CODE;
    else score += std::max(0, IME_INITIAL_SCORE_BASE -
                              (initLen - typedLen) * IME_INITIAL_SCORE_OVERMATCH_UNIT);
    int chars = (int)(word.length() / 3);
    score += std::max(0, IME_INITIAL_SCORE_BASE -
                         std::abs(chars - typedLen) * IME_INITIAL_SCORE_CHAR_DISTANCE_UNIT);
    if (chars == typedLen) score += IME_INITIAL_SCORE_LENGTH_MATCH_BONUS;
    if (chars >= 2) score += IME_SCORE_MULTI_CHAR_BONUS;
    return score;
}

static std::string userInitialForCode(const std::string &code) {
    if (code.find('\'') != std::string::npos) return "";
    return pinyinInitialCodeCompat(code);
}

static std::string zeroInitialAlias(const std::string &code) {
    if (code == "i") return "yi";
    if (code == "ia") return "ya";
    if (code == "ian") return "yan";
    if (code == "iang") return "yang";
    if (code == "iao") return "yao";
    if (code == "ie") return "ye";
    if (code == "in") return "yin";
    if (code == "ing") return "ying";
    if (code == "iong") return "yong";
    if (code == "iu" || code == "iou") return "you";
    if (code == "u") return "wu";
    if (code == "ua") return "wa";
    if (code == "uai") return "wai";
    if (code == "uan") return "wan";
    if (code == "uang") return "wang";
    if (code == "uei" || code == "ui") return "wei";
    if (code == "uen" || code == "un") return "wen";
    if (code == "uo") return "wo";
    if (code == "ve" || code == "ue") return "yue";
    return "";
}

static std::string leadingZeroInitialAliasCode(const std::string &code) {
    int maxLen = std::min<int>(5, code.length());
    for (int len = maxLen; len >= 1; len--) {
        std::string alias = zeroInitialAlias(code.substr(0, len));
        if (!alias.empty()) return alias + code.substr(len);
    }
    return "";
}

static std::string pinyinSpellingAliasCode(const std::string &code) {
    if (code.empty()) return "";
    std::string out = code;
    bool changed = false;
    for (size_t i = 0; i < out.size(); i++) {
        if (out[i] == 'v' && i > 0 && strchr("jqxy", out[i - 1])) {
            out[i] = 'u';
            changed = true;
        }
    }
    for (size_t i = 0; i + 2 < out.size(); i++) {
        if ((out[i] == 'l' || out[i] == 'n') && out[i + 1] == 'u' && out[i + 2] == 'e') {
            out[i + 1] = 'v';
            changed = true;
        }
    }
    return changed ? out : "";
}

static void addUniqueString(std::vector<std::string> &items, const std::string &value) {
    if (value.empty()) return;
    for (auto &item : items) if (item == value) return;
    items.push_back(value);
}

static bool fuzzyOptionEnabledInConfig(const std::string &cfg, const char *name) {
    if (cfg.empty() || cfg == "0" || cfg == "off" || cfg == "none") return false;
    if (cfg == "1" || cfg == "all") return true;
    std::string needle = name;
    std::string token;
    auto flush = [&]() -> bool {
        if (token == needle) return true;
        if (needle == "zcs" && (token == "z" || token == "c" || token == "s")) return true;
        if (needle == "nl" && (token == "ln" || token == "n/l" || token == "l/n")) return true;
        if (needle == "eneng" && (token == "eng" || token == "en/eng" || token == "eng/en")) return true;
        if (needle == "ining" && (token == "ing" || token == "in/ing" || token == "ing/in")) return true;
        return false;
    };
    for (char ch : cfg) {
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        if ((ch >= 'a' && ch <= 'z') || ch == '/') {
            token += ch;
        } else {
            if (!token.empty() && flush()) return true;
            token.clear();
        }
    }
    return !token.empty() && flush();
}

static void addFuzzyPrefixAlias(std::vector<std::string> &out, const std::string &code,
                                const char *from, const char *to) {
    if (code.length() < strlen(from) + 1) return;
    size_t fl = strlen(from);
    if (code.compare(0, fl, from) != 0) return;
    if (!strchr("aeiouv", code[fl])) return;
    addUniqueString(out, std::string(to) + code.substr(fl));
}

static void addFuzzyFinalAlias(std::vector<std::string> &out, const std::string &code,
                               const char *from, const char *to) {
    std::vector<ime::PinyinSplit> splits = ime::PinyinEngine::splitVariants(code, false, 4);
    size_t fromLen = strlen(from);
    for (auto &split : splits) {
        for (size_t i = 0; i < split.tokens.size(); i++) {
            const std::string &s = split.tokens[i].text;
            if (s.length() <= fromLen || s.compare(s.length() - fromLen, fromLen, from) != 0)
                continue;
            std::string alias;
            for (size_t j = 0; j < split.tokens.size(); j++) {
                std::string part = split.tokens[j].text;
                if (j == i)
                    part = part.substr(0, part.length() - fromLen) + to;
                alias += part;
            }
            addUniqueString(out, alias);
        }
    }
}

static void addFuzzyAliasCodes(std::vector<std::string> &out, const std::string &code,
                               const std::string &fuzzyCfg) {
    if (code.length() < 2) return;
    if (fuzzyOptionEnabledInConfig(fuzzyCfg, "zcs")) {
        addFuzzyPrefixAlias(out, code, "zh", "z");
        addFuzzyPrefixAlias(out, code, "ch", "c");
        addFuzzyPrefixAlias(out, code, "sh", "s");
        addFuzzyPrefixAlias(out, code, "z", "zh");
        addFuzzyPrefixAlias(out, code, "c", "ch");
        addFuzzyPrefixAlias(out, code, "s", "sh");
    }
    if (fuzzyOptionEnabledInConfig(fuzzyCfg, "nl")) {
        addFuzzyPrefixAlias(out, code, "n", "l");
        addFuzzyPrefixAlias(out, code, "l", "n");
    }
    if (fuzzyOptionEnabledInConfig(fuzzyCfg, "eneng")) {
        addFuzzyFinalAlias(out, code, "en", "eng");
        addFuzzyFinalAlias(out, code, "eng", "en");
    }
    if (fuzzyOptionEnabledInConfig(fuzzyCfg, "ining")) {
        addFuzzyFinalAlias(out, code, "in", "ing");
        addFuzzyFinalAlias(out, code, "ing", "in");
    }
}

static std::string fuzzyInitialAliasCode(const std::string &code, const std::string &fuzzyCfg) {
    if (code.length() < 2 || !fuzzyOptionEnabledInConfig(fuzzyCfg, "zcs")) return "";
    auto withPrefix = [&](const char *from, const char *to) -> std::string {
        size_t fl = strlen(from);
        if (code.compare(0, fl, from) != 0) return "";
        if (code.length() == fl) return "";
        if (!strchr("aeiouv", code[fl])) return "";
        return std::string(to) + code.substr(fl);
    };
    std::string alias;
    if (!(alias = withPrefix("zh", "z")).empty()) return alias;
    if (!(alias = withPrefix("ch", "c")).empty()) return alias;
    if (!(alias = withPrefix("sh", "s")).empty()) return alias;
    if (!(alias = withPrefix("z", "zh")).empty()) return alias;
    if (!(alias = withPrefix("c", "ch")).empty()) return alias;
    if (!(alias = withPrefix("s", "sh")).empty()) return alias;
    return "";
}

static std::vector<std::string> alternateInputCodes(const std::string &code,
                                                   const std::string &fuzzyCfg) {
    std::vector<std::string> out;
    std::string leading = leadingZeroInitialAliasCode(code);
    addUniqueString(out, leading);
    std::string spelling = pinyinSpellingAliasCode(code);
    addUniqueString(out, spelling);
    if (!spelling.empty()) addUniqueString(out, leadingZeroInitialAliasCode(spelling));
    std::string fuzzy = fuzzyInitialAliasCode(code, fuzzyCfg);
    addUniqueString(out, fuzzy);
    addFuzzyAliasCodes(out, code, fuzzyCfg);
    if (!fuzzy.empty()) {
        addUniqueString(out, leadingZeroInitialAliasCode(fuzzy));
        addUniqueString(out, pinyinSpellingAliasCode(fuzzy));
    }
    return out;
}

static std::vector<std::string> alternateInputCodes(const std::string &code) {
    return alternateInputCodes(code, g_settings.imeFuzzy());
}

static std::vector<std::string> alternateLearningCodes(const std::string &code) {
    std::vector<std::string> out;
    std::string compact = ime::PinyinEngine::removeSplit(ime::PinyinEngine::normalize(code));
    if (!compact.empty() && compact != code) out.push_back(compact);
    for (auto &alias : alternateInputCodes(compact)) {
        if (alias != code && alias != compact) addUniqueString(out, alias);
    }
    return out;
}

static bool userCodeMatchesPrefix(const std::string &entryCode, const char *typed, int typedLen,
                                  std::string *matchedCode = nullptr) {
    if ((int)entryCode.length() >= typedLen && strncmp(entryCode.c_str(), typed, typedLen) == 0) {
        if (matchedCode) *matchedCode = entryCode;
        return true;
    }
    if (entryCode.find('\'') == std::string::npos) return false;
    std::string compact = ime::PinyinEngine::removeSplit(entryCode);
    if ((int)compact.length() >= typedLen && strncmp(compact.c_str(), typed, typedLen) == 0) {
        if (matchedCode) *matchedCode = compact;
        return true;
    }
    return false;
}

struct ImePerfTrace {
    const std::string &code;
    const std::vector<std::string> &candidates;
    int64_t startUs = IME_PERF_NOW();
    int64_t setupUs = 0;
    int64_t userUs = 0;
    int64_t singleUs = 0;
    int64_t segUs = 0;
    int64_t userPhraseUs = 0;
    int64_t phraseUs = 0;
    int64_t phraseSortUs = 0;
    int64_t userInitialUs = 0;
    int64_t initialUs = 0;
    int64_t shorthandUs = 0;
    int64_t prefixWordUs = 0;
    int64_t partialUs = 0;
    int64_t recentUs = 0;
    int64_t sentenceUs = 0;
    // Sub-timings already contained in setupUs/userUs above. Reported for
    // attribution only, deliberately NOT summed into trackedUs/otherUs.
    int64_t rebuildUs = 0;        // setupUs subset: full user-word index rebuild
    int64_t metaUs = 0;           // setupUs subset: alias/primarySplit recompute
    int64_t userScanFixedUs = 0;  // userUs subset: fixed user-dict scan
    int64_t userScanDynUs = 0;    // userUs subset: dynamic user-dict scan
    int64_t segSplitUs = 0;       // segUs subset: splitVariants (incl. aliases)
    int64_t segMatchUs = 0;       // segUs subset: index lookup + match/score loop
    int64_t segSortUs = 0;        // segUs subset: segMatches sort + append
    int64_t segInitUs = 0;        // userInitUs subset: Phase 4c scan (index + score loop)
    int64_t segInitDedupUs = 0;   // segInitUs subset: addSegPrefixCandidates x2 (dedup)
    int64_t segInitBoostUs = 0;   // segInitUs subset: context/stable boost calls
    int64_t segInitRestUs = 0;    // segInitUs subset: remainder (maturity/score/RankedList)
    int64_t segInitSortUs = 0;    // userInitUs subset: Phase 4c sort + append (disjoint from segInitUs)
    int64_t userInitSortUs = 0;   // userInitUs subset: Phase 5 sort + append
    bool rebuilt = false;
    bool hasVowel = false;
    bool incomplete = false;
    bool fixedPaging = false;
    size_t limit = 0;
    const char *exitName = "end";

    ImePerfTrace(const std::string &c, const std::vector<std::string> &cand)
        : code(c), candidates(cand) {}

    ~ImePerfTrace() {
        int64_t totalUs = IME_PERF_NOW() - startUs;
        if (totalUs < IME_PERF_SLOW_US &&
            setupUs < IME_PERF_SLOW_US &&
            userUs < IME_PERF_SLOW_US &&
            singleUs < IME_PERF_SLOW_US &&
            segUs < IME_PERF_SLOW_US &&
            phraseUs < IME_PERF_SLOW_US &&
            userInitialUs < IME_PERF_SLOW_US &&
            initialUs < IME_PERF_SLOW_US &&
            shorthandUs < IME_PERF_SLOW_US &&
            prefixWordUs < IME_PERF_SLOW_US &&
            partialUs < IME_PERF_SLOW_US &&
            recentUs < IME_PERF_SLOW_US &&
            sentenceUs < IME_PERF_SLOW_US)
            return;
        int64_t trackedUs = setupUs + userUs + singleUs + segUs + userPhraseUs +
                            phraseUs + phraseSortUs + userInitialUs + initialUs +
                            shorthandUs + prefixWordUs + partialUs + recentUs + sentenceUs;
        int64_t otherUs = totalUs > trackedUs ? totalUs - trackedUs : 0;
        ESP_LOGW(IME_TAG,
                 "perf lookup code='%s' exit=%s total=%lldus cand=%u limit=%u hv=%d inc=%d fixed=%d "
                 "setup=%lld[rebuild=%lld r=%d meta=%lld] user=%lld[fixed=%lld dyn=%lld] "
                 "single=%lld seg=%lld[split=%lld match=%lld sort=%lld] userPhrase=%lld "
                 "phrase=%lld sort=%lld userInit=%lld[segInit=%lld dedup=%lld boost=%lld rest=%lld siSort=%lld uiSort=%lld] "
                 "init=%lld shorthand=%lld prefixWord=%lld partial=%lld recent=%lld sentence=%lld other=%lld",
                 code.c_str(), exitName, (long long)totalUs, (unsigned)candidates.size(),
                 (unsigned)limit, hasVowel ? 1 : 0, incomplete ? 1 : 0, fixedPaging ? 1 : 0,
                 (long long)setupUs, (long long)rebuildUs, rebuilt ? 1 : 0, (long long)metaUs,
                 (long long)userUs, (long long)userScanFixedUs, (long long)userScanDynUs,
                 (long long)singleUs,
                 (long long)segUs, (long long)segSplitUs, (long long)segMatchUs, (long long)segSortUs,
                 (long long)userPhraseUs,
                 (long long)phraseUs, (long long)phraseSortUs,
                 (long long)userInitialUs, (long long)segInitUs,
                 (long long)segInitDedupUs, (long long)segInitBoostUs, (long long)segInitRestUs,
                 (long long)segInitSortUs, (long long)userInitSortUs,
                 (long long)initialUs, (long long)shorthandUs, (long long)prefixWordUs,
                 (long long)partialUs,
                 (long long)recentUs, (long long)sentenceUs, (long long)otherUs);
    }
};

#if PJOURNAL_IME_PERF_LOG
// 整句相位的子计时/计数。`perf sentence` 只报一个总数, 而这一相位要在每个 pos 上做
// 三件不同的事(词典词弧 seek、单字表查表解码、用户词弧扫桶), 不拆开就只能靠猜。
// 只在 perflog 固件里存在, shipping 编译出来一个字节都没有。
struct SentencePerfSub {
    int64_t wordArcUs = 0;   // 词弧 seek + 组内取词
    int64_t singleArcUs = 0; // 单字弧: isValidSyllable + 查表 + 逐条解码
    int64_t userArcUs = 0;   // 用户词库扫桶(固定 + 动态)
    int64_t dpUs = 0;        // 计数排序 + beam DP
    int64_t emitUs = 0;      // 回溯父链 + appendCandidate
    int seekCalls = 0;       // wordGroupSeek 调用次数 = 探过的前缀长度数
    int sylProbes = 0;       // 通过 isValidSyllable 的 (pos,cl) 数
    int singleRecords = 0;   // 单字表里实际取到的记录数
    int userBucketHits = 0;  // 用户词库命中的 (pos, 桶) 数
};
static SentencePerfSub g_sentencePerf;
#endif

static void appendUtf8(uint32_t cp, std::string &out) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

static std::string lastUtf8Char(const std::string &text) {
    if (text.empty()) return "";
    size_t pos = text.size() - 1;
    while (pos > 0 && (((unsigned char)text[pos] & 0xC0) == 0x80)) pos--;
    return text.substr(pos);
}

static size_t utf8CharEnd(const std::string &text, size_t pos) {
    if (pos >= text.size()) return text.size();
    size_t next = pos + 1;
    while (next < text.size() && (((unsigned char)text[next] & 0xC0) == 0x80)) next++;
    return next;
}

static std::string utf8CharAt(const std::string &text, size_t pos) {
    if (pos >= text.size()) return "";
    size_t end = utf8CharEnd(text, pos);
    return text.substr(pos, end - pos);
}

static uint32_t utf8CodepointAt(const std::string &text, size_t pos) {
    if (pos >= text.size()) return 0;
    const unsigned char *s = (const unsigned char *)text.data();
    unsigned char c = s[pos];
    if (c < 0x80) return c;
    if ((c & 0xE0) == 0xC0 && pos + 1 < text.size())
        return ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[pos + 1] & 0x3F);
    if ((c & 0xF0) == 0xE0 && pos + 2 < text.size())
        return ((uint32_t)(c & 0x0F) << 12) |
               ((uint32_t)(s[pos + 1] & 0x3F) << 6) |
               (uint32_t)(s[pos + 2] & 0x3F);
    return 0;
}

static inline bool isCjkCodepoint(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF);
}

static bool isCjkChar(const std::string &text) {
    return isCjkCodepoint(utf8CodepointAt(text, 0));
}

static bool validPredictEntry(const std::string &key, const std::string &word) {
    if (!isCjkChar(utf8CharAt(key, 0)) || !isCjkChar(utf8CharAt(word, 0))) return false;
    int keyChars = 0;
    for (size_t pos = 0; pos < key.size() && keyChars <= 4; ) {
        std::string ch = utf8CharAt(key, pos);
        if (!isCjkChar(ch)) return false;
        pos = utf8CharEnd(key, pos);
        keyChars++;
    }
    if (keyChars < 1 || keyChars > 4) return false;
    int chars = 0;
    for (size_t pos = 0; pos < word.size() && chars <= 4; ) {
        std::string ch = utf8CharAt(word, pos);
        if (!isCjkChar(ch)) return false;
        pos = utf8CharEnd(word, pos);
        chars++;
    }
    return chars >= 1 && chars <= 4;
}

static uint32_t candidateHash(const std::string &text) {
    uint32_t h = 2166136261u;
    for (unsigned char c : text) {
        h ^= c;
        h *= 16777619u;
    }
    return h ? h : 1;
}

static std::string userEntryKey(const std::string &code, const std::string &word, bool trad) {
    std::string key;
    key.reserve(code.size() + word.size() + 3);
    key += code;
    key += '\t';
    key += word;
    key += '\t';
    key += trad ? '1' : '0';
    return key;
}

static bool parseUserDictLine(const std::string &raw, std::string &code,
                              std::string &word, int &count, bool &trad) {
    std::string line = str_trim(raw);
    if (line.length() < 3) return false;
    auto sp1 = line.find(' ');
    if (sp1 == std::string::npos || sp1 < 1) return false;
    auto sp2 = line.find(' ', sp1 + 1);
    code = line.substr(0, sp1);
    count = 1;
    trad = false;
    if (sp2 != std::string::npos) {
        word = line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string tail = line.substr(sp2 + 1);
        auto sp3 = tail.find(' ');
        std::string cntStr = (sp3 == std::string::npos) ? tail : tail.substr(0, sp3);
        bool validCount = !cntStr.empty();
        for (char cc : cntStr)
            if (cc < '0' || cc > '9') { validCount = false; break; }
        if (validCount) {
            count = 0;
            for (char cc : cntStr) count = count * 10 + (cc - '0');
        }
        if (count < 1) count = 1;
        if (sp3 != std::string::npos) {
            std::string fl = tail.substr(sp3 + 1);
            if (fl == "1" || fl == "t" || fl == "T") trad = true;
        }
    } else {
        word = line.substr(sp1 + 1);
    }
    return code.length() >= 1 && word.length() >= 2;
}

static std::string userDictJournalPath(const char *path) {
    return std::string(path) + USERDICT_JOURNAL_SUFFIX;
}

static std::vector<std::string> cjkCharsOf(const std::string &text, int maxChars = 16) {
    std::vector<std::string> chars;
    for (size_t pos = 0; pos < text.size() && (int)chars.size() < maxChars; ) {
        std::string ch = utf8CharAt(text, pos);
        if (!isCjkChar(ch)) {
            chars.clear();
            return chars;
        }
        chars.push_back(ch);
        pos = utf8CharEnd(text, pos);
    }
    return chars;
}

static std::string cjkTailText(const std::string &text, int maxChars) {
    std::vector<std::string> chars = cjkCharsOf(text, 16);
    if (chars.empty()) return "";
    std::string out;
    int start = std::max<int>(0, (int)chars.size() - maxChars);
    for (int i = start; i < (int)chars.size(); i++) out += chars[i];
    return out;
}

static void addContextTailKeys(std::vector<std::string> &keys, const std::string &text) {
    addUniqueString(keys, cjkTailText(text, 4));
    addUniqueString(keys, cjkTailText(text, 3));
    addUniqueString(keys, cjkTailText(text, 2));
    addUniqueString(keys, lastUtf8Char(text));
}

static int utf8TextCharCount(const std::string &text) {
    int count = 0;
    for (size_t pos = 0; pos < text.size(); ) {
        pos = utf8CharEnd(text, pos);
        count++;
    }
    return count;
}

static bool allSameCjkChars(const std::string &text) {
    std::vector<std::string> chars = cjkCharsOf(text, 8);
    if (chars.size() < 2) return false;
    for (size_t i = 1; i < chars.size(); i++) {
        if (chars[i] != chars[0]) return false;
    }
    return true;
}

static bool isWeakSinglePredictTail(const std::string &word) {
    static const char *WEAK[] = {
        "的", "了", "着", "过", "在", "是", "有", "和", "与", "及",
        "就", "都", "也", "还", "很", "更", "最", "把", "被", "给",
        "吗", "呢", "吧", "啊", "呀", "哦", "嗯", nullptr
    };
    if (utf8TextCharCount(word) != 1) return false;
    for (int i = 0; WEAK[i]; i++) {
        if (word == WEAK[i]) return true;
    }
    return false;
}

static bool isWeakAutoPhraseChar(const std::string &word) {
    static const char *WEAK[] = {
        "的", "了", "着", "过", "在", "是", "有", "和", "与", "及",
        "就", "都", "也", "还", "很", "更", "最", "把", "被", "给",
        "我", "你", "他", "她", "它", "这", "那", nullptr
    };
    if (utf8TextCharCount(word) != 1) return false;
    for (int i = 0; WEAK[i]; i++) {
        if (word == WEAK[i]) return true;
    }
    return false;
}

static bool noisyPredictPair(const std::string &key, const std::string &word) {
    if (!validPredictEntry(key, word)) return true;
    if (key == word) return true;
    if (allSameCjkChars(key) || allSameCjkChars(word)) return true;
    if (utf8TextCharCount(key) <= 1 && isWeakSinglePredictTail(word)) return true;
    return false;
}

struct RankedPredictCandidate {
    int score;
    int sourceRank;
    int order;
    std::string key;
    std::string word;
};

static void addRankedPredictCandidate(std::vector<RankedPredictCandidate> &items,
                                      const std::string &key,
                                      const std::string &word,
                                      int score,
                                      int sourceRank,
                                      int order) {
    if (noisyPredictPair(key, word)) return;
    for (auto &item : items) {
        if (item.word == word) {
            if (score > item.score ||
                (score == item.score && sourceRank > item.sourceRank) ||
                (score == item.score && sourceRank == item.sourceRank && order < item.order)) {
                item.score = score;
                item.sourceRank = sourceRank;
                item.order = order;
                item.key = key;
            }
            return;
        }
    }
    items.push_back({score, sourceRank, order, key, word});
}

struct RankedCandidate {
    int score;
    int candLen;
    int sourceRank;
    std::string word;
};

static void sortRankedCandidates(std::vector<RankedCandidate> &items) {
    std::stable_sort(items.begin(), items.end(),
        [](const RankedCandidate &a, const RankedCandidate &b) {
            if (a.score != b.score) return a.score > b.score;
            if (a.sourceRank != b.sourceRank) return a.sourceRank > b.sourceRank;
            return a.word.length() < b.word.length();
        });
}

// Ranked candidate accumulator keyed by word. Replacing the old linear "is this
// word already present" scan keeps the per-record build loops O(n) instead of
// O(n^2) string comparisons, which dominated the wide scan phases.
struct RankedList {
    std::vector<RankedCandidate> items;
    std::unordered_map<std::string, uint16_t> index;

    void add(const std::string &word, int candLen, int score, int sourceRank) {
        auto it = index.find(word);
        if (it != index.end()) {
            RankedCandidate &item = items[it->second];
            if (score > item.score || (score == item.score && sourceRank > item.sourceRank)) {
                item.score = score;
                item.candLen = candLen;
                item.sourceRank = sourceRank;
            }
            return;
        }
        if (items.size() >= UINT16_MAX) return;
        index.emplace(word, (uint16_t)items.size());
        items.push_back({score, candLen, sourceRank, word});
    }
    void sort() { sortRankedCandidates(items); }
    // Keep only the first `keep` entries after sorting. The word index no longer
    // matches the shrunk vector, so drop it -- these lists are only read afterwards.
    void truncate(size_t keep) {
        if (items.size() <= keep) return;
        items.resize(keep);
        index.clear();
    }
    size_t size() const { return items.size(); }
    bool empty() const { return items.empty(); }
};

static std::string predictKeyForCommittedText(const std::string &text) {
    std::string tail = cjkTailText(text, 4);
    if (!tail.empty()) return tail;
    return lastUtf8Char(text);
}

static bool isAsciiPunctKey(int key) {
    return key >= 0x21 && key <= 0x7E &&
           !((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
             (key >= '0' && key <= '9'));
}

static bool isStandardPagePrevKey(int key) {
    return key == IME_KEY_UP || key == '-' || key == ';' || key == ',';
}

static bool isStandardPageNextKey(int key) {
    return key == IME_KEY_DOWN || key == '=' || key == '.';
}

static bool isEnglishPagePrevKey(int key) {
    return key == IME_KEY_UP || key == ';' || key == ',';
}

static bool isEnglishPageNextKey(int key) {
    return key == IME_KEY_DOWN || key == '=';
}

static bool isVModePagePrevKey(int key) {
    return key == IME_KEY_UP || key == ';' || key == ',';
}

static bool isVModePageNextKey(int key) {
    return key == IME_KEY_DOWN || key == '=' || key == '\'' || key == '.';
}

static bool isPredictPagePrevKey(int key) {
    return key == IME_KEY_UP || key == '-';
}

static bool isPredictPageNextKey(int key) {
    return key == IME_KEY_DOWN || key == '=';
}

static std::string imePunctForKey(int key) {
    std::string out;
    switch (key) {
    case ',':  out = "，"; break;
    case '.':  out = "。"; break;
    case '?':  out = "？"; break;
    case ';':  out = "；"; break;
    case ':':  out = "："; break;
    case '!':  out = "！"; break;
    default:
        if (key >= 0x21 && key <= 0x7E) out.assign(1, (char)key);
        break;
    }
    return out;
}

// 词组是否含繁体字形(trad_table.h 位图, U+346E-U+9FD3)。
static bool wordHasTrad(const std::string &w) {
    const char *p = w.c_str();
    while (*p) {
        unsigned char c = (unsigned char)*p;
        uint32_t cp;
        if (c < 0x80) { cp = c; p += 1; }
        else if ((c & 0xE0) == 0xC0) { cp = ((c & 0x1F) << 6) | ((unsigned char)p[1] & 0x3F); p += 2; }
        else if ((c & 0xF0) == 0xE0) { cp = ((c & 0x0F) << 12) | (((unsigned char)p[1] & 0x3F) << 6) | ((unsigned char)p[2] & 0x3F); p += 3; }
        else if ((c & 0xF8) == 0xF0) { cp = ((c & 0x07) << 18) | (((unsigned char)p[1] & 0x3F) << 12) | (((unsigned char)p[2] & 0x3F) << 6) | ((unsigned char)p[3] & 0x3F); p += 4; }
        else { p += 1; continue; }
        if (cp >= kTradLo && cp <= kTradHi) {
            uint32_t off = cp - kTradLo;
            if ((kTradBitmap[off / 8] >> (off % 8)) & 1) return true;
        }
    }
    return false;
}

// 词组在当前显示模式下是否显示: 繁体模式隐藏含简体字形的词组(wf!=0);
// 简体模式隐藏含繁体字形的词组; 单字(≤3字节)不受影响。
static bool wordVisible(bool trad, const std::string &w, uint8_t wf) {
    if (trad) return wf == 0;
    if (w.size() <= 3) return true;
    return !wordHasTrad(w);
}

// Embedded dictionary symbols (from CMakeLists EMBED_FILES "ime/ime_table_pinyin.bin")
extern const uint8_t ime_table_pinyin_bin_start[] asm("_binary_ime_table_pinyin_bin_start");
extern const uint8_t ime_table_pinyin_bin_end[]   asm("_binary_ime_table_pinyin_bin_end");

#if PJOURNAL_IME_ENABLE_LIANGFEN
// Embedded liangfen dictionary
extern const uint8_t liangfen_bin_start[] asm("_binary_liangfen_bin_start");
extern const uint8_t liangfen_bin_end[]   asm("_binary_liangfen_bin_end");
#endif

// Embedded English word list
extern const uint8_t english_words_txt_start[] asm("_binary_english_words_txt_start");
extern const uint8_t english_words_txt_end[]   asm("_binary_english_words_txt_end");

static inline std::string str_trim(const std::string &s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool IME::parseHeader(const uint8_t *hdrIndex, size_t total) {
    if (!_dict.parse(hdrIndex, total)) {
        ESP_LOGE(IME_TAG, "bad dictionary magic");
        return false;
    }
    _scheme = (Scheme)_dict.scheme();
    _codeLen = _dict.codeLen();
    _recordSize = _dict.recordSize();
    switch (_scheme) {
    case PINYIN:    _maxCode = 63; break;
    case SHUANGPIN: _maxCode = 2; break;
    case WUBI:
    default:        _maxCode = 4; break;
    }
    _count = _dict.singleCount();
    _recordBase = HEADER_SIZE + (size_t)INDEX_ENTRIES * 4;
    return true;
}

bool IME::begin() {
    if (_loaded) return true;
    _blob = ime_table_pinyin_bin_start;
    _blobSize = (size_t)(ime_table_pinyin_bin_end - ime_table_pinyin_bin_start);
    if (_blobSize < HEADER_SIZE || !parseHeader(_blob, _blobSize)) {
        _blob = nullptr;
        return false;
    }
    _loaded = true;
    _imeDebugLog = g_settings.imeDebug();
    _sentenceMode = g_settings.imeSentence();
    _docCtxMode = g_settings.imeDocContext();
    _highlightSelectMode = g_settings.imeCandidateHighlight();
    _fuzzyConfigCache = g_settings.imeFuzzy();
    _fuzzyConfigCacheUs = esp_timer_get_time();
    static const char *NAMES[] = {"Wubi", "Pinyin", "Shuangpin"};
    ESP_LOGI(IME_TAG, "ready: %s, %u records, codeLen %d",
             NAMES[_scheme <= SHUANGPIN ? _scheme : 0], (unsigned)_count, _codeLen);
    return true;
}

bool IME::loadUserDictFile(const char *path, std::vector<UserEntry> &entries,
                           bool &dirty, size_t maxEntries) {
    entries.clear();
    FILE *f = fopen(path, "r");
    if (!f) { dirty = false; return false; }

    // Read the whole file
    std::string allData;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) allData.append(buf, n);
    fclose(f);
    if (allData.empty()) { dirty = false; return true; }

    // Parse lines (same format as before: "code word count" per line). The
    // dynamic dictionaries can grow past 64KB, so parse the whole file that was
    // already read into memory instead of silently truncating at the old cap.
    bool hadDuplicates = false;
    // Hash the (code, word, trad) key instead of rescanning `entries` per line:
    // the dynamic dict allows 5000 entries, where the old linear scan was O(n^2).
    std::unordered_map<std::string, size_t> entryIndex;
    entryIndex.reserve(allData.size() / 12 + 16);
    size_t pos = 0;
    while (pos < allData.length()) {
        size_t nl = allData.find('\n', pos);
        std::string line;
        if (nl == std::string::npos) {
            line = allData.substr(pos);
            pos = allData.length();
        } else {
            line = allData.substr(pos, nl - pos);
            pos = nl + 1;
        }
        std::string code;
        std::string word;
        int count = 1;
        bool trad = false;
        if (parseUserDictLine(line, code, word, count, trad)) {
            auto existingIt = entryIndex.find(userEntryKey(code, word, trad));
            if (existingIt != entryIndex.end()) {
                UserEntry &existing = entries[existingIt->second];
                hadDuplicates = true;
                if (existing.count < count) existing.count = count;
            } else {
                if (entries.size() >= userDictHighWater(maxEntries)) {
                    compactUserEntries(entries, maxEntries);
                    hadDuplicates = true;
                    entryIndex.clear();
                    entryIndex.reserve(entries.size() * 2 + 1);
                    for (size_t i = 0; i < entries.size(); i++)
                        entryIndex[userEntryKey(entries[i].code, entries[i].word, entries[i].trad)] = i;
                }
                entries.push_back({code, word, count, trad, userInitialForCode(code)});
                entryIndex[userEntryKey(code, word, trad)] = entries.size() - 1;
            }
        }
    }
    if (compactUserEntries(entries, maxEntries)) hadDuplicates = true;
    // 加载期间只标脏, 不写 SD: 写盘任务和主线程读 journal 会抢同一条 SD 总线
    // (实测一次 25KB 整表重写被拖到 1.3s, 把 journal 合并也一起拖慢)。所有词典
    // 读完后由 loadUserDict 末尾统一落盘。
    dirty = hadDuplicates;
    if (entries.size() > 0)
        ESP_LOGI(IME_TAG, "loaded %zu user words from %s", entries.size(), path);
    return true;
}

void IME::loadUserDict() {
    // 每个词典单独打一次 HEAP, 目的是把"约 99KB 内部 RAM"这笔账摊到具体是哪个文件
    // (fixed / dynamic / predict / reject) 上 —— 单看总量只知道总共花了多少, 不知道
    // 该收哪个。4 个文件 + 后面的索引重建各一条, 差值就是各自的净占用。
    IO_PROBE("loadUserDict", "合计");
    IO_PROBE_HEAP("词典加载前");
    {
        IO_PROBE("loadUserDictFile", "fixed");
        loadUserDictFile(USERDICT_FIXED_PATH, _fixedUserWords, _fixedUserDirty, USERDICT_FIXED_LIMIT);
    }
    IO_PROBE_HEAP("加载后 fixed");
    {
        IO_PROBE("loadUserDictFile", "dynamic");
        loadUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty, USERDICT_DYNAMIC_LIMIT);
    }
    IO_PROBE_HEAP("加载后 dynamic");
    {
        IO_PROBE("loadUserDictFile", "predict");
        loadUserDictFile(USERPREDICT_PATH, _userPredictWords, _userPredictDirty, USERPREDICT_LIMIT);
    }
    IO_PROBE_HEAP("加载后 predict");
    {
        IO_PROBE("loadUserDictFile", "reject");
        loadUserDictFile(USERPREDICT_REJECT_PATH, _userPredictRejectWords, _userPredictRejectDirty, USERPREDICT_REJECT_LIMIT);
    }
    IO_PROBE_HEAP("加载后 reject");
    bool fixedJournal = false;
    bool dynamicJournal = false;
    bool predictJournal = false;
    {
        IO_PROBE("loadUserDictJournal", "fixed");
        fixedJournal = loadUserDictJournal(USERDICT_FIXED_PATH, _fixedUserWords, _fixedUserDirty, USERDICT_FIXED_LIMIT);
    }
    {
        IO_PROBE("loadUserDictJournal", "dynamic");
        dynamicJournal = loadUserDictJournal(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty, USERDICT_DYNAMIC_LIMIT);
    }
    {
        IO_PROBE("loadUserDictJournal", "predict");
        predictJournal = loadUserDictJournal(USERPREDICT_PATH, _userPredictWords, _userPredictDirty, USERPREDICT_LIMIT);
    }
    IO_PROBE_HEAP("journal 合并后");
    for (auto it = _userPredictWords.begin(); it != _userPredictWords.end(); ) {
        if (!validPredictEntry(it->code, it->word)) {
            it = _userPredictWords.erase(it);
            _userPredictDirty = true;
        } else {
            ++it;
        }
    }
    // 所有词典读完后才落盘: 加载期间写 SD 会和 journal 读取抢总线(实测把一次
    // 25KB 整表重写拖到 1.3s)。journal 的删除并进同一个写盘任务, 只有整表写成功
    // 才 unlink; 写失败时 journal 留着, 下次开机重新合并。
    auto saveLoaded = [&](const char *dictPath, std::vector<UserEntry> &entries,
                          bool &dirty, bool journalMerged) {
        if (dirty) {
            saveUserDictFile(dictPath, entries, dirty,
                             journalMerged ? userDictJournalPath(dictPath).c_str() : nullptr);
        } else if (journalMerged) {
            // 表没脏却合并了 journal(理论上不会发生, 合并出新词一定置脏), 直接清。
            clearUserDictJournal(dictPath);
        }
    };
    saveLoaded(USERDICT_FIXED_PATH, _fixedUserWords, _fixedUserDirty, fixedJournal);
    saveLoaded(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty, dynamicJournal);
    saveLoaded(USERPREDICT_PATH, _userPredictWords, _userPredictDirty, predictJournal);
    saveLoaded(USERPREDICT_REJECT_PATH, _userPredictRejectWords, _userPredictRejectDirty, false);
    markUserWordIndexesDirty("load");
    _userPredictIndexDirty = true;
    _userDictLoaded = true;
}

void IME::ensureUserDictLoaded() {
    if (!_userDictLoaded) loadUserDict();
}

bool IME::compactUserEntries(std::vector<UserEntry> &entries, size_t limit) {
    bool changed = false;
    std::stable_sort(entries.begin(), entries.end(),
        [](const UserEntry &a, const UserEntry &b) {
            return a.count > b.count;
        });
    if (entries.size() > limit) {
        entries.resize(limit);
        changed = true;
    }
    return changed;
}

// ── 用户词典异步写盘 ────────────────────────────────────────────────────
//
// 为什么: SD 实测写 32KB 要 28ms(约 1.1MB/s, 1-bit 总线 20MHz)。整表重写
// userpredict.txt(2000 条) 单文件 128ms, 一次空闲落盘 4 个整表合计 190~230ms,
// 全部挂在主循环上。用户打完词组停顿 >400ms 时触发, 下一个按键就排在它后面 ——
// 这就是"打稍微长一点的词组会卡一下"。
//
// 拆法: 序列化(纯 CPU, ~10ms)留在主线程, SD 写(慢)交给独立任务。两者之间只传
// **已序列化好的字符串**, 不共享任何可变状态, 所以不需要锁 —— 主线程的代价从
// 190ms 降到序列化的那 ~10ms, 按键路径不再被 SD 拖住。
//
// 数据安全: 入队成功即清 dirty(数据已完整在队列里)。万一写盘失败, 新增条目仍在
// journal 文件里, 下次启动 loadUserDictJournal 会重新合并回来 —— 这也是 journal
// 机制本来就有的兜底。
//
// 运行期的词典落盘**不删 journal**: 同步版本是"整表写完紧跟着 unlink(journal)",
// 两步在同一次调用里, 不可能被插进来。异步之后这两步之间隔了一个任务调度, 而用户
// 完全可能在空闲落盘刚入队后马上接着打字 —— 新词追加进 journal 文件, 紧跟着整表
// 按**入队时**的快照重写(不含新词)并删掉 journal, 那个词就没了。所以会话内 journal
// 只增不减, 等到下次启动 loadUserDictJournal 把它合并回整表。
//
// journal 的清理放在启动期: loadUserDict 把"整表重写 + 写成功后删 journal"作为
// 同一个写盘任务入队(removeAfter), 只有 safeWriteFile 成功才 unlink —— 表没落盘
// 就绝不会删 journal。这样清理时机仍是单线程的启动期, 且不会出现"表旧了、日志也
// 没了"。代价只是日志文件在一个会话内单调增长, 一个词一行、几十字节, 到下次启动
// 就清了。
struct UserDictWriteJob {
    std::string path;
    std::string data;
    bool replace = false;        // true=整表重写(safeWriteFile), false=追加("a")
    // 非空时: 整表**写成功后**才 unlink 这个文件(用于清 journal)。失败则保留,
    // 由下次启动重新合并。必须和重写放在同一个任务里判断, 不能拆成下一条队列
    // 消息 —— 那样只能保证顺序, 保证不了"前一条成功了"。
    std::string removeAfter;
};

static QueueHandle_t s_userDictWriteQueue = nullptr;
static TaskHandle_t s_userDictWriteTask = nullptr;
// 已入队但尚未写完的任务数。队列本身看不到"正在写的那一条"(xQueueReceive 之后
// 它就不在队列里了), 休眠/退出时光等队列空会漏掉最后一条, 所以额外计这个数。
// 主线程只加、写盘任务只减 —— 但两边跑在不同核上, 普通 int 的读-改-写会被对方
// 插进来丢掉一次更新(尤其写盘任务优先级更高, 主线程刚 send 完就被抢占), 所以用
// atomic。顺手把"先加后 send"的顺序定死, 消掉 send 成功与计数之间的那个窗口。
static std::atomic<int> s_userDictWritesOutstanding{0};

static void userDictWriterTask(void *) {
    for (;;) {
        UserDictWriteJob *job = nullptr;
        if (xQueueReceive(s_userDictWriteQueue, &job, portMAX_DELAY) != pdTRUE) continue;
        if (!job) continue;
        bool ok;
        if (job->replace) {
            // 整表重写走 safeWriteFile(写 .tmp → fsync → rename), 不直接以 "w"
            // 打开目标文件 —— "w" 会立刻截断原文件, 写到一半掉电就整本词典没了。
            // 原来的同步路径就是 safeWriteFile, 挪到任务里不能把这份原子性丢掉。
            // tmp 与目标同目录, rename 在 FATFS 上是元数据操作, 不搬数据。
            ok = safeWriteFile(job->path, job->data);
        } else {
            // journal 是"追加 + 写完删"的语义, 不需要原子性: 写坏了下一次
            // loadUserDictJournal 重新合并即可。
            mkdir("/sdcard/settings", 0777);
            FILE *f = fopen(job->path.c_str(), "a");
            ok = false;
            if (f) {
                size_t n = fwrite(job->data.data(), 1, job->data.size(), f);
                fflush(f);
                fsync(fileno(f));
                ok = (n == job->data.size()) && (fclose(f) == 0);
            }
        }
        if (!ok) {
            ESP_LOGE(IME_TAG, "async userdict write failed: %s", job->path.c_str());
            IO_PROBE_HEAP("异步写盘失败");
        } else if (!job->removeAfter.empty()) {
            // 整表已经落盘, journal 里的内容全部在表里了, 这时删才安全。
            if (unlink(job->removeAfter.c_str()) != 0 && errno != ENOENT)
                ESP_LOGW(IME_TAG, "journal unlink failed: %s", job->removeAfter.c_str());
        }
        delete job;
        s_userDictWritesOutstanding.fetch_sub(1, std::memory_order_release);
    }
}

// 惰性创建(第一次入队时)。任务栈 4096 字节只能来自内部 RAM —— 这是本次改动
// 额外花掉的唯一一笔内部 RAM, 换来主循环不再被 SD 写阻塞。
static bool ensureUserDictWriter() {
    if (s_userDictWriteTask) return true;
    if (!s_userDictWriteQueue) {
        // 一次加载最多 4 个整表重写(journal 删除随同一个任务执行), 留足余量
        // 让运行期的追加任务不会因为启动期排队而失败。
        s_userDictWriteQueue = xQueueCreate(12, sizeof(UserDictWriteJob *));
        if (!s_userDictWriteQueue) return false;
    }
    if (xTaskCreatePinnedToCore(userDictWriterTask, "udict_wr", 4096, nullptr, 3,
                                &s_userDictWriteTask, 1) != pdPASS) {
        s_userDictWriteTask = nullptr;
        ESP_LOGE(IME_TAG, "userdict writer task create failed");
        return false;
    }
    return true;
}

static bool enqueueUserDictWrite(const std::string &path, std::string &&data,
                                 bool replace, const char *removeAfter) {
    // 空表也允许走写盘, 前提是还带着"写完删 journal": 否则空表会把 journal
    // 留下来, 下次开机又合并一遍。
    if (data.empty() && (!removeAfter || !*removeAfter)) return true;
    if (!ensureUserDictWriter()) return false;
    UserDictWriteJob *job = new (std::nothrow) UserDictWriteJob;
    if (!job) return false;
    job->path = path;
    job->data = std::move(data);
    job->replace = replace;
    if (removeAfter && *removeAfter) job->removeAfter = removeAfter;
    // 先加后 send: 反过来会有一个"已在队列里但没计数"的窗口, 正好被
    // waitUserDictWritesDrained 撞上就会误判成写完。
    s_userDictWritesOutstanding.fetch_add(1, std::memory_order_acquire);
    if (xQueueSend(s_userDictWriteQueue, &job, pdMS_TO_TICKS(200)) != pdTRUE) {
        s_userDictWritesOutstanding.fetch_sub(1, std::memory_order_release);
        delete job;
        return false;
    }
    return true;
}

bool IME::waitUserDictWritesDrained(int timeout_ms) {
    if (!s_userDictWriteQueue) return true;
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        // 两个条件都要: 计数管"正在写的那一条", 队列长度管"还没被取走的"。
        bool idle = (s_userDictWritesOutstanding.load(std::memory_order_acquire) <= 0) &&
                    (uxQueueMessagesWaiting(s_userDictWriteQueue) == 0);
        if (idle) return true;
        if (esp_timer_get_time() > deadline) {
            ESP_LOGW(IME_TAG, "userdict write queue still busy after %d ms", timeout_ms);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void IME::saveUserDictFile(const char *path, std::vector<UserEntry> &entries, bool &dirty,
                           const char *journalToDelete) {
    if (!dirty) return;

    // Write in descending-count order, but leave `entries` untouched: the lookup
    // indexes store positional indices, so reordering the vector here would
    // invalidate them and force a full rebuild on the next keystroke. Sort a
    // permutation of indices and walk that instead.
    std::vector<uint32_t> order(entries.size());
    for (uint32_t i = 0; i < (uint32_t)order.size(); i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return entries[a].count > entries[b].count;
    });

    // 只序列化, 不碰 SD。这段是纯 CPU, 主线程的代价就到这里为止。
    std::string data;
    data.reserve(entries.size() * 24 + 16);
    for (uint32_t i : order) {
        const UserEntry &p = entries[i];
        data += p.code;
        data += ' ';
        data += p.word;
        data += ' ';
        data += std::to_string(p.count);
        if (p.trad) data += " 1";
        data += '\n';
    }

    char probeDetail[96];
    snprintf(probeDetail, sizeof(probeDetail), "%s  %u 条", path, (unsigned)entries.size());
    IO_PROBE("序列化(主线程)", probeDetail);

    if (!enqueueUserDictWrite(path, std::move(data), true, journalToDelete)) {
        // 队列满/任务建不起来: 保持 dirty, 下次空闲再试(不丢数据)。
        ESP_LOGW(IME_TAG, "enqueue failed, %s stays dirty", path);
        return;
    }
    dirty = false;
}

bool IME::loadUserDictJournal(const char *path, std::vector<UserEntry> &entries,
                              bool &dirty, size_t maxEntries) {
    std::string journal = userDictJournalPath(path);
    FILE *f = fopen(journal.c_str(), "r");
    if (!f) return false;

    bool changed = false;
#if PJOURNAL_IME_PERF_LOG
    // 启动期合并 journal 曾是"首次激活输入法"耗时的主体: 旧实现每碰到水位线就
    // stable_sort + 重建哈希, 4338 行会压 5 次。这里记下 merge 的行数/压紧次数
    // 和总时长, 用来确认改成"先收集、最后压一次"之后仍只有一次。
    int64_t perfStartUs = IME_PERF_NOW();
    int perfLines = 0;
    int perfCompactions = 0;
#endif
    std::unordered_map<std::string, size_t> entryIndex;
    entryIndex.reserve(entries.size() * 2 + 1);
    for (size_t i = 0; i < entries.size(); i++)
        entryIndex[userEntryKey(entries[i].code, entries[i].word, entries[i].trad)] = i;

    // journal 里的新词先收进 pending, 全部读完后一次并入再压紧。pending 的上限
    // 只是防御超长 journal 把 PSRAM 顶爆; 正常 journal(几千行)会一次读完、
    // 最后只 compact 一次。
    const size_t pendingCap = maxEntries * 2;
    std::vector<UserEntry> pending;
    std::unordered_map<std::string, size_t> pendingIndex;
    pending.reserve(std::min(maxEntries, (size_t)512));

    auto foldPending = [&]() {
        for (auto &e : pending)
            entries.push_back(std::move(e));
        pending.clear();
        pendingIndex.clear();
        compactUserEntries(entries, maxEntries);
        entryIndex.clear();
        entryIndex.reserve(entries.size() * 2 + 1);
        for (size_t i = 0; i < entries.size(); i++)
            entryIndex[userEntryKey(entries[i].code, entries[i].word, entries[i].trad)] = i;
#if PJOURNAL_IME_PERF_LOG
        perfCompactions++;
#endif
    };

    char buf[256];
    while (fgets(buf, sizeof(buf), f)) {
#if PJOURNAL_IME_PERF_LOG
        perfLines++;
#endif
        std::string code;
        std::string word;
        int count = 1;
        bool trad = false;
        if (!parseUserDictLine(buf, code, word, count, trad)) continue;
        std::string key = userEntryKey(code, word, trad);
        auto existingIt = entryIndex.find(key);
        if (existingIt != entryIndex.end()) {
            UserEntry &existing = entries[existingIt->second];
            if (existing.count < count) {
                existing.count = count;
                changed = true;
            }
            continue;
        }
        auto pendingIt = pendingIndex.find(key);
        if (pendingIt != pendingIndex.end()) {
            UserEntry &p = pending[pendingIt->second];
            if (p.count < count) p.count = count;
            continue;
        }
        pending.push_back({code, word, count, trad, userInitialForCode(code)});
        pendingIndex[key] = pending.size() - 1;
        changed = true;
        if (pending.size() >= pendingCap) foldPending();
    }
    fclose(f);
    if (!pending.empty()) {
        for (auto &e : pending)
            entries.push_back(std::move(e));
    }
    if (compactUserEntries(entries, maxEntries)) changed = true;
#if PJOURNAL_IME_PERF_LOG
    if (!pending.empty()) perfCompactions++;
    ESP_LOGW(IME_TAG, "perf journal-merge %s lines=%d compactions=%d entries=%u %lldus",
             path, perfLines, perfCompactions, (unsigned)entries.size(),
             (long long)(IME_PERF_NOW() - perfStartUs));
#endif
    if (changed) {
        dirty = true;
        // journal 不在这里删: 调用方会在整表写盘成功后把删除任务排到写盘队列里,
        // 由 FIFO 保证"先落表、后删日志"。写失败时 journal 保留, 下次开机重合并。
        return true;
    }
    clearUserDictJournal(path);
    return false;
}

void IME::appendUserDictJournal(const char *path, const UserEntry &entry) {
    if (!path || !entry.code.length() || !entry.word.length()) return;
    mkdir("/sdcard/settings", 0777);
    std::string journal = userDictJournalPath(path);
    FILE *f = fopen(journal.c_str(), "a");
    if (!f) return;
    std::string line = entry.code + " " + entry.word + " " + std::to_string(entry.count)
                     + (entry.trad ? " 1" : "") + "\n";
    fwrite(line.data(), 1, line.size(), f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

void IME::queueUserDictJournal(const char *path, const UserEntry &entry) {
    if (!path || !entry.code.length() || !entry.word.length()) return;
    _pendingUserDictJournal.push_back({path, entry});
    if (_pendingUserDictJournalSinceUs == 0)
        _pendingUserDictJournalSinceUs = esp_timer_get_time();
    // 不在这里落盘。journal 是"追加 + fflush + fsync + fclose", 挂在按键路径上
    // 就是可感知的卡顿(见 flushUserDictSaves 的说明)。队列正常情况下由主循环空闲
    // tick 排空, 这里只在积压超过兜底上限时(即空闲 tick 一直没能排空)强制写一次。
    if (_pendingUserDictJournal.size() >= USERDICT_JOURNAL_MAX_PENDING)
        flushUserDictJournal(true);
}

void IME::flushUserDictJournal(bool force) {
    if (_pendingUserDictJournal.empty()) {
        _pendingUserDictJournalSinceUs = 0;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (!force && _pendingUserDictJournal.size() < USERDICT_JOURNAL_BATCH_LIMIT &&
        _pendingUserDictJournalSinceUs > 0 &&
        now - _pendingUserDictJournalSinceUs < USERDICT_JOURNAL_DEFER_US)
        return;

    char probeDetail[96];
    snprintf(probeDetail, sizeof(probeDetail), "%u 条 / %s", (unsigned)_pendingUserDictJournal.size(),
             force ? "强制" : "空闲");
    IO_PROBE("flushUserDictJournal", probeDetail);

    std::vector<std::string> paths;
    for (auto &item : _pendingUserDictJournal) {
        bool seen = false;
        for (auto &path : paths) {
            if (path == item.path) { seen = true; break; }
        }
        if (!seen) paths.push_back(item.path);
    }
    // 只序列化并入队, 不在这里 fopen/fsync —— 那是写盘任务的事。
    std::vector<PendingJournalEntry> failed;
    for (auto &path : paths) {
        std::string data;
        for (auto &item : _pendingUserDictJournal) {
            if (item.path != path) continue;
            const UserEntry &entry = item.entry;
            data += entry.code;
            data += ' ';
            data += entry.word;
            data += ' ';
            data += std::to_string(entry.count);
            if (entry.trad) data += " 1";
            data += '\n';
        }
        if (data.empty()) continue;
        if (!enqueueUserDictWrite(userDictJournalPath(path.c_str()), std::move(data),
                                  false, nullptr)) {
            // 入队失败: 这些条目留在待写队列里, 下轮再试。
            for (auto &item : _pendingUserDictJournal)
                if (item.path == path) failed.push_back(item);
        }
    }
    _pendingUserDictJournal = std::move(failed);
    if (_pendingUserDictJournal.empty()) _pendingUserDictJournalSinceUs = 0;
}

void IME::clearUserDictJournal(const char *path) {
    if (!path) return;
    std::string journal = userDictJournalPath(path);
    unlink(journal.c_str());
}

void IME::markUserDictDirty(bool &dirty, const char *path, const UserEntry *entry) {
    dirty = true;
    if (path && entry) queueUserDictJournal(path, *entry);
    if (_deferredUserDictSinceUs == 0)
        _deferredUserDictSinceUs = esp_timer_get_time();
}

// force=false 只登记"有改动待落盘", 不写 SD —— 按键路径(commit / bumpFrequency /
// penalizeUserWord / rejectPredictWord / bumpPredictFrequency / 删除模式)全部走这条。
// 一次落盘最多包含 4 个词典的整表重写(stable_sort + 逐条重新序列化)加上 journal 的
// 一次 fsync, 搁在按键处理里就是"停一下再敲, 第一个键顿一顿"。
//
// 真正的写盘只有两个入口:
//   1) 空闲 flushUserDictSavesIdle() —— 主循环判定用户已静默后调用
//   2) 强制 force=true —— 休眠/退出/关闭输入法这些必须落盘的时刻
void IME::flushUserDictSaves(bool force) {
    if (!force) {
        if (_deferredUserDictSinceUs == 0)
            _deferredUserDictSinceUs = esp_timer_get_time();
        return;
    }
    flushUserDictJournal(true);
    saveUserDictFile(USERDICT_FIXED_PATH, _fixedUserWords, _fixedUserDirty);
    saveUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty);
    saveUserDictFile(USERPREDICT_PATH, _userPredictWords, _userPredictDirty);
    saveUserDictFile(USERPREDICT_REJECT_PATH, _userPredictRejectWords, _userPredictRejectDirty);
    _deferredUserDictSinceUs = 0;
    // 上面 5 次调用只是"排进队列", 真正落盘在 udict_wr 任务里。强制路径的调用方
    // (休眠/退出/关闭输入法)此后可能不再被调度 —— 尤其在 enterLightSleep 之后,
    // 主循环停转, 队列里没写完的任务就再也没机会写完, 数据只留在 journal 里等下次
    // 启动恢复。所以这里必须等它排空。超时不清 dirty 是故意的: 没写完就该重试。
    if (!waitUserDictWritesDrained(10000)) {
        _dynamicUserDirty = _userPredictDirty = _fixedUserDirty = _userPredictRejectDirty = true;
    }
}

// 空闲落盘: 主循环在"距上次按键已静默"时调用。这里保留原有的两级节流
// (journal: 积满 16 条或距首条 500ms; 整表: 距首次标脏 2s), 只是把触发时机从
// "下一个按键"换成了"用户停手了" —— 节流本来就按挂钟计时, 之前等于把这次写盘
// 预约到了某个按键上, 现在它落在没有输入的空档里。
void IME::flushUserDictSavesIdle() {
    int64_t now = esp_timer_get_time();
    // 上一次落盘失败后, 退避窗口内直接不碰 SD(见 USERDICT_IDLE_RETRY_BACKOFF_US)。
    if (_idleFlushBackoffUntilUs > now) return;

    // 诊断: 外层量整次空闲落盘(含 journal), 内层只量 4 个整表重写。差额就是 journal。
    // 这条只在空闲 tick 里出现, 所以可以全打 —— 顺便能看出节流到底有没有生效
    // (打了很多条却是 0 条写入 = 节流拦住了, 并没有真的碰 SD)。
    IO_PROBE("空闲落盘合计", "");
    flushUserDictJournal(false);
    if (!_dynamicUserDirty && !_userPredictDirty && !_fixedUserDirty && !_userPredictRejectDirty) {
        _deferredUserDictSinceUs = 0;
        _idleFlushBackoffUntilUs = 0;
        return;
    }
    if (_deferredUserDictSinceUs > 0 &&
        now - _deferredUserDictSinceUs < USERDICT_DEFER_SAVE_US)
        return;
    {
        IO_PROBE("空闲落盘:4 个整表", "");
        saveUserDictFile(USERDICT_FIXED_PATH, _fixedUserWords, _fixedUserDirty);
        saveUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty);
        saveUserDictFile(USERPREDICT_PATH, _userPredictWords, _userPredictDirty);
        saveUserDictFile(USERPREDICT_REJECT_PATH, _userPredictRejectWords, _userPredictRejectDirty);
    }
    if (!_dynamicUserDirty && !_userPredictDirty && !_fixedUserDirty && !_userPredictRejectDirty) {
        _deferredUserDictSinceUs = 0;
        _idleFlushBackoffUntilUs = 0;
    } else {
        // 还有 dirty = 这次没写成功。别在 200ms 后再来一轮:
        // 那会在内存已经紧张时反复 fopen, 正是崩溃的成因。
        _idleFlushBackoffUntilUs = now + USERDICT_IDLE_RETRY_BACKOFF_US;
    }
}

void IME::markUserWordIndexesDirty(const char *reason) {
    _userWordIndexesDirty = true;
    _indexDirtyReason = reason;
}

void IME::indexUserWordEntry(uint16_t idx, const UserEntry &p,
                             UserCodeIndex &codeIndex,
                             UserCodeIndex &initialIndex,
                             UserPrefixIndex &codePrefixIndex,
                             UserPrefixIndex &initialPrefixIndex) {
    int codeKey = segPrefixKey(p.code.c_str(), (int)p.code.length());
    if (codeKey < 26 * 26) codeIndex[codeKey].push_back(idx);
    std::string codePrefixKey = userPrefixKeyString(p.code.c_str(), (int)p.code.length());
    if (!codePrefixKey.empty()) codePrefixIndex[codePrefixKey].push_back(idx);
    if (!p.initial.empty()) {
        int initialKey = segPrefixKey(p.initial.c_str(), (int)p.initial.length());
        if (initialKey < 26 * 26) initialIndex[initialKey].push_back(idx);
        std::string initialPrefixKey = userPrefixKeyString(p.initial.c_str(), (int)p.initial.length());
        if (!initialPrefixKey.empty()) initialPrefixIndex[initialPrefixKey].push_back(idx);
    }
    if (p.code.find('\'') != std::string::npos) {
        std::string compact = ime::PinyinEngine::removeSplit(p.code);
        int compactKey = segPrefixKey(compact.c_str(), (int)compact.length());
        if (compactKey < 26 * 26 && compactKey != codeKey)
            codeIndex[compactKey].push_back(idx);
        std::string compactPrefixKey = userPrefixKeyString(compact.c_str(), (int)compact.length());
        if (!compactPrefixKey.empty() && compactPrefixKey != codePrefixKey)
            codePrefixIndex[compactPrefixKey].push_back(idx);
    }
}

void IME::sortUserIndexMaps(const std::vector<UserEntry> &entries,
                            UserCodeIndex &codeIndex,
                            UserCodeIndex &initialIndex,
                            UserPrefixIndex &codePrefixIndex,
                            UserPrefixIndex &initialPrefixIndex) {
    auto sortByCount = [&](auto &map) {
        for (auto &kv : map) {
            std::stable_sort(kv.second.begin(), kv.second.end(),
                [&](uint16_t a, uint16_t b) {
                    int ca = a < entries.size() ? entries[a].count : 0;
                    int cb = b < entries.size() ? entries[b].count : 0;
                    return ca > cb;
                });
        }
    };
    sortByCount(codeIndex);
    sortByCount(initialIndex);
    sortByCount(codePrefixIndex);
    sortByCount(initialPrefixIndex);
}

void IME::sortUserIndexMapsAfterAppend(const std::vector<UserEntry> &entries,
                                       UserCodeIndex &codeIndex,
                                       UserCodeIndex &initialIndex,
                                       UserPrefixIndex &codePrefixIndex,
                                       UserPrefixIndex &initialPrefixIndex) {
    auto countOf = [&entries](uint16_t i) {
        return i < entries.size() ? entries[i].count : 0;
    };
    auto repairIfNeeded = [&](PsramU16Vec &bucket) {
        size_t n = bucket.size();
        if (n < 2) return;
        if (countOf(bucket[n - 2]) >= countOf(bucket[n - 1])) return;
        std::stable_sort(bucket.begin(), bucket.end(),
                         [&](uint16_t a, uint16_t b) { return countOf(a) > countOf(b); });
    };
    auto sweep = [&](auto &map) {
        for (auto &kv : map) repairIfNeeded(kv.second);
    };
    sweep(codeIndex);
    sweep(initialIndex);
    sweep(codePrefixIndex);
    sweep(initialPrefixIndex);
}

void IME::rebuildUserWordIndexes() {
    if (!_userWordIndexesDirty) return;
    IO_PROBE("rebuildUserWordIndexes", _indexDirtyReason ? _indexDirtyReason : "-");
    // 索引(4 个 vector 值 + 4 个 string 键的 map)是内部 RAM 的另一个大头, 而且它是
    // "第一次用到才建"的懒加载 —— 上面 loadUserDict 的探针看不到它, 只有真正敲了
    // 字、触发第一次查询后才会显现。所以这里也各打一条。
    IO_PROBE_HEAP("索引重建前");
#if PJOURNAL_IME_PERF_LOG
    int64_t perfStartUs = esp_timer_get_time();
#endif
    auto build = [](const std::vector<UserEntry> &entries,
                    UserCodeIndex &codeIndex,
                    UserCodeIndex &initialIndex,
                    UserPrefixIndex &codePrefixIndex,
                    UserPrefixIndex &initialPrefixIndex,
                    int64_t &insertUs, int64_t &sortUs) {
        codeIndex.clear();
        initialIndex.clear();
        codePrefixIndex.clear();
        initialPrefixIndex.clear();
        int64_t insertStartUs = IME_PERF_NOW();
        for (size_t i = 0; i < entries.size() && i <= UINT16_MAX; i++)
            indexUserWordEntry((uint16_t)i, entries[i], codeIndex, initialIndex,
                               codePrefixIndex, initialPrefixIndex);
        int64_t sortStartUs = IME_PERF_NOW();
        insertUs += sortStartUs - insertStartUs;
        sortUserIndexMaps(entries, codeIndex, initialIndex, codePrefixIndex, initialPrefixIndex);
        sortUs += IME_PERF_NOW() - sortStartUs;
    };
    int64_t insertUs = 0, sortUs = 0;
    build(_fixedUserWords, _fixedUserCodeIndex, _fixedUserInitialIndex,
          _fixedUserCodePrefixIndex, _fixedUserInitialPrefixIndex, insertUs, sortUs);
    build(_dynamicUserWords, _dynamicUserCodeIndex, _dynamicUserInitialIndex,
          _dynamicUserCodePrefixIndex, _dynamicUserInitialPrefixIndex, insertUs, sortUs);
    _userWordIndexesDirty = false;
    IO_PROBE_HEAP("索引重建后");
#if PJOURNAL_IME_PERF_LOG
    // Logged unconditionally (not behind the slow-lookup threshold): rebuilds are
    // rare -- one per newly learned word -- and the point is to watch this cost as
    // the user dictionary grows, even when the surrounding lookup stays fast.
    ESP_LOGW(IME_TAG, "perf rebuild fixed=%u dyn=%u by=%s insert=%lld sort=%lld total=%lldus",
             (unsigned)_fixedUserWords.size(), (unsigned)_dynamicUserWords.size(),
             _indexDirtyReason ? _indexDirtyReason : "-",
             (long long)insertUs, (long long)sortUs,
             (long long)(esp_timer_get_time() - perfStartUs));
#endif
}

void IME::appendUserWordIndexEntry(size_t entryIdx) {
    // A pending rebuild means the maps are stale (an erase or compaction shifted
    // indices), so appending on top would leave a partial index. Keep the dirty flag
    // set and let the next lookup rebuild everything.
    if (_userWordIndexesDirty || entryIdx > UINT16_MAX) {
        markUserWordIndexesDirty("append-stale");
        return;
    }
#if PJOURNAL_IME_PERF_LOG
    int64_t perfStartUs = esp_timer_get_time();
#endif
    indexUserWordEntry((uint16_t)entryIdx, _dynamicUserWords[entryIdx],
                       _dynamicUserCodeIndex, _dynamicUserInitialIndex,
                       _dynamicUserCodePrefixIndex, _dynamicUserInitialPrefixIndex);
    sortUserIndexMapsAfterAppend(_dynamicUserWords, _dynamicUserCodeIndex, _dynamicUserInitialIndex,
                                _dynamicUserCodePrefixIndex, _dynamicUserInitialPrefixIndex);
#if PJOURNAL_IME_PERF_LOG
    ESP_LOGW(IME_TAG, "perf index-append dyn=%u idx=%u total=%lldus",
             (unsigned)_dynamicUserWords.size(), (unsigned)entryIdx,
             (long long)(esp_timer_get_time() - perfStartUs));
#endif
}

void IME::rebuildUserPredictIndex() {
    if (!_userPredictIndexDirty) return;
#if PJOURNAL_IME_PERF_LOG
    int64_t perfStartUs = IME_PERF_NOW();
#endif
    _userPredictIndex.clear();
    for (size_t i = 0; i < _userPredictWords.size() && i <= UINT16_MAX; i++) {
        _userPredictIndex[_userPredictWords[i].code].push_back((uint16_t)i);
    }
    _userPredictIndexDirty = false;
#if PJOURNAL_IME_PERF_LOG
    ESP_LOGW(IME_TAG, "perf predict-index rebuild=%u %lldus",
             (unsigned)_userPredictWords.size(), (long long)(IME_PERF_NOW() - perfStartUs));
#endif
}

void IME::removeUserWord(const std::string &code, const std::string &word) {
    ensureUserDictLoaded();
    for (auto it = _dynamicUserWords.begin(); it != _dynamicUserWords.end(); ++it) {
        if (it->code == code && it->word == word && it->trad == _trad) {
            _dynamicUserWords.erase(it);
            markUserWordIndexesDirty("removeWord");
            _dynamicUserDirty = true;
            saveUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty);
            return;
        }
    }
}

void IME::clearUserDict() {
    ensureUserDictLoaded();
    if (_dynamicUserWords.empty()) return;
    _dynamicUserWords.clear();
    markUserWordIndexesDirty("clearAll");
    _dynamicUserDirty = true;
    saveUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty);
}

void IME::pruneUserDict(int minCount) {
    ensureUserDictLoaded();
    auto it = _dynamicUserWords.begin();
    while (it != _dynamicUserWords.end()) {
        if (it->count < minCount) {
            it = _dynamicUserWords.erase(it);
            markUserWordIndexesDirty("prune");
            _dynamicUserDirty = true;
        } else ++it;
    }
    if (_dynamicUserDirty) saveUserDictFile(USERDICT_DYNAMIC_PATH, _dynamicUserWords, _dynamicUserDirty);
}

const std::vector<IME::UserEntryView> IME::userDictEntries(UserDictKind kind) const {
    const std::vector<UserEntry> &src =
        (kind == FIXED_DICT) ? _fixedUserWords :
        (kind == PREDICT_DICT) ? _userPredictWords : _dynamicUserWords;
    std::vector<UserEntryView> out;
    out.reserve(src.size());
    for (auto &p : src) out.push_back({p.code, p.word, p.count, p.trad});
    return out;
}

bool IME::addUserDictEntry(UserDictKind kind, const std::string &code, const std::string &word) {
    return addUserDictEntry(kind, code, word, 1, _trad);
}

bool IME::addUserDictEntry(UserDictKind kind, const std::string &code, const std::string &word,
                           int count, bool trad) {
    ensureUserDictLoaded();
    if (word.length() < 3 || code.length() == 0) return false;
    if (kind == PREDICT_DICT && !validPredictEntry(code, word)) return false;
    if (count < 1) count = 1;
    std::vector<UserEntry> &entries =
        (kind == FIXED_DICT) ? _fixedUserWords :
        (kind == PREDICT_DICT) ? _userPredictWords : _dynamicUserWords;
    bool &dirty =
        (kind == FIXED_DICT) ? _fixedUserDirty :
        (kind == PREDICT_DICT) ? _userPredictDirty : _dynamicUserDirty;
    const char *path =
        (kind == FIXED_DICT) ? USERDICT_FIXED_PATH :
        (kind == PREDICT_DICT) ? USERPREDICT_PATH : USERDICT_DYNAMIC_PATH;
    size_t limit =
        (kind == FIXED_DICT) ? USERDICT_FIXED_LIMIT :
        (kind == PREDICT_DICT) ? USERPREDICT_LIMIT : USERDICT_DYNAMIC_LIMIT;
    for (auto &p : entries) {
        if (p.code == code && p.word == word && p.trad == trad) {
            p.count += count;
            dirty = true;
            if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
            else markUserWordIndexesDirty("addEntry");
            saveUserDictFile(path, entries, dirty);
            return true;
        }
    }
    if (entries.size() >= limit) {
        if (kind == FIXED_DICT) return false;
        compactUserEntries(entries, limit);
        if (entries.size() >= limit) entries.pop_back();
        if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
        else markUserWordIndexesDirty("addEntry-compact");
    }
    entries.push_back({code, word, count, trad, userInitialForCode(code)});
    if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
    else markUserWordIndexesDirty("addEntry-new");
    dirty = true;
    saveUserDictFile(path, entries, dirty);
    return true;
}

int IME::addUserDictEntries(UserDictKind kind, const std::vector<UserEntryView> &items,
                            int *skipped) {
    ensureUserDictLoaded();
    int skippedCount = 0;
    int imported = 0;
    if (items.empty()) {
        if (skipped) *skipped = 0;
        return 0;
    }

    std::vector<UserEntry> &entries =
        (kind == FIXED_DICT) ? _fixedUserWords :
        (kind == PREDICT_DICT) ? _userPredictWords : _dynamicUserWords;
    bool &dirty =
        (kind == FIXED_DICT) ? _fixedUserDirty :
        (kind == PREDICT_DICT) ? _userPredictDirty : _dynamicUserDirty;
    const char *path =
        (kind == FIXED_DICT) ? USERDICT_FIXED_PATH :
        (kind == PREDICT_DICT) ? USERPREDICT_PATH : USERDICT_DYNAMIC_PATH;
    size_t limit =
        (kind == FIXED_DICT) ? USERDICT_FIXED_LIMIT :
        (kind == PREDICT_DICT) ? USERPREDICT_LIMIT : USERDICT_DYNAMIC_LIMIT;

    std::unordered_map<std::string, size_t> entryIndex;
    entryIndex.reserve(entries.size() * 2 + items.size() * 2 + 1);
    for (size_t i = 0; i < entries.size(); i++)
        entryIndex[userEntryKey(entries[i].code, entries[i].word, entries[i].trad)] = i;

    bool changed = false;
    for (auto &item : items) {
        if (item.word.length() < 3 || item.code.length() == 0 ||
            (kind == PREDICT_DICT && !validPredictEntry(item.code, item.word))) {
            skippedCount++;
            continue;
        }
        int count = item.count < 1 ? 1 : item.count;
        auto existingIt = entryIndex.find(userEntryKey(item.code, item.word, item.trad));
        if (existingIt != entryIndex.end()) {
            entries[existingIt->second].count += count;
            imported++;
            changed = true;
            continue;
        }
        if (entries.size() >= limit) {
            if (kind == FIXED_DICT) {
                skippedCount++;
                continue;
            }
            compactUserEntries(entries, limit);
            if (entries.size() >= limit) entries.pop_back();
            entryIndex.clear();
            entryIndex.reserve(entries.size() * 2 + items.size() * 2 + 1);
            for (size_t i = 0; i < entries.size(); i++)
                entryIndex[userEntryKey(entries[i].code, entries[i].word, entries[i].trad)] = i;
        }
        entries.push_back({item.code, item.word, count, item.trad, userInitialForCode(item.code)});
        entryIndex[userEntryKey(item.code, item.word, item.trad)] = entries.size() - 1;
        imported++;
        changed = true;
    }

    if (changed) {
        if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
        else markUserWordIndexesDirty("addEntries");
        dirty = true;
        saveUserDictFile(path, entries, dirty);
    }
    if (skipped) *skipped = skippedCount;
    return imported;
}

void IME::removeUserDictEntries(UserDictKind kind, const std::vector<int> &indices) {
    ensureUserDictLoaded();
    std::vector<UserEntry> &entries =
        (kind == FIXED_DICT) ? _fixedUserWords :
        (kind == PREDICT_DICT) ? _userPredictWords : _dynamicUserWords;
    bool &dirty =
        (kind == FIXED_DICT) ? _fixedUserDirty :
        (kind == PREDICT_DICT) ? _userPredictDirty : _dynamicUserDirty;
    const char *path =
        (kind == FIXED_DICT) ? USERDICT_FIXED_PATH :
        (kind == PREDICT_DICT) ? USERPREDICT_PATH : USERDICT_DYNAMIC_PATH;
    for (int n = (int)entries.size() - 1; n >= 0; n--) {
        if (std::find(indices.begin(), indices.end(), n) != indices.end()) {
            entries.erase(entries.begin() + n);
            dirty = true;
            if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
            else markUserWordIndexesDirty("removeEntries");
        }
    }
    if (dirty) saveUserDictFile(path, entries, dirty);
}

void IME::clearUserDict(UserDictKind kind) {
    ensureUserDictLoaded();
    std::vector<UserEntry> &entries =
        (kind == FIXED_DICT) ? _fixedUserWords :
        (kind == PREDICT_DICT) ? _userPredictWords : _dynamicUserWords;
    bool &dirty =
        (kind == FIXED_DICT) ? _fixedUserDirty :
        (kind == PREDICT_DICT) ? _userPredictDirty : _dynamicUserDirty;
    const char *path =
        (kind == FIXED_DICT) ? USERDICT_FIXED_PATH :
        (kind == PREDICT_DICT) ? USERPREDICT_PATH : USERDICT_DYNAMIC_PATH;
    if (entries.empty()) return;
    entries.clear();
    if (kind == PREDICT_DICT) _userPredictIndexDirty = true;
    else markUserWordIndexesDirty("clearKind");
    dirty = true;
    saveUserDictFile(path, entries, dirty);
}

size_t IME::userDictSize(UserDictKind kind) const {
    return (kind == FIXED_DICT) ? _fixedUserWords.size() :
           (kind == PREDICT_DICT) ? _userPredictWords.size() : _dynamicUserWords.size();
}

void IME::loadEnglishDict() {
    if (_englishDictLoaded) return;
    _englishDictLoaded = true;
    _englishWords.clear();

    auto addWord = [&](const std::string &raw) {
        std::string w = str_trim(raw);
        if (w.empty() || _englishWords.size() >= ENGLISHDICT_LIMIT) return;
        bool ok = true;
        for (char c : w) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '\'' || c == '-' || c == '_')) {
                ok = false;
                break;
            }
        }
        if (ok) {
            for (char &c : w) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            _englishWords.push_back(w);
        }
    };

    FILE *f = fopen(ENGLISHDICT_PATH, "r");
    if (f) {
        char buf[128];
        while (fgets(buf, sizeof(buf), f) && _englishWords.size() < ENGLISHDICT_LIMIT) {
            addWord(buf);
        }
        fclose(f);
    }

    const char *embeddedStart = (const char *)english_words_txt_start;
    const char *embeddedEnd = (const char *)english_words_txt_end;
    if (_englishWords.empty() && embeddedEnd > embeddedStart) {
        const char *p = embeddedStart;
        const char *end = embeddedEnd;
        std::string line;
        while (p < end && _englishWords.size() < ENGLISHDICT_LIMIT) {
            char c = *p++;
            if (c == '\n' || c == '\r') {
                addWord(line);
                line.clear();
            } else {
                line += c;
            }
        }
        addWord(line);
    }

    if (_englishWords.empty()) {
        for (auto w : BUILTIN_ENGLISH_WORDS) _englishWords.push_back(w);
    }
    std::sort(_englishWords.begin(), _englishWords.end());
    _englishWords.erase(std::unique(_englishWords.begin(), _englishWords.end()), _englishWords.end());
}

static std::string chineseDigits(uint64_t n, bool financial) {
    static const char *LOW[] = {"零","一","二","三","四","五","六","七","八","九"};
    static const char *FIN[] = {"零","壹","贰","叁","肆","伍","陆","柒","捌","玖"};
    static const char *UNIT_LOW[] = {"","十","百","千"};
    static const char *UNIT_FIN[] = {"","拾","佰","仟"};
    static const char *GROUP[] = {"","万","亿","兆"};
    const char **D = financial ? FIN : LOW;
    const char **U = financial ? UNIT_FIN : UNIT_LOW;
    if (n == 0) return D[0];

    auto groupText = [&](int g) {
        std::string out;
        bool zeroPending = false;
        for (int pos = 3; pos >= 0; pos--) {
            int base = 1;
            for (int i = 0; i < pos; i++) base *= 10;
            int digit = (g / base) % 10;
            if (digit == 0) {
                if (!out.empty()) zeroPending = true;
                continue;
            }
            if (zeroPending) {
                out += D[0];
                zeroPending = false;
            }
            if (!(pos == 1 && digit == 1 && out.empty() && !financial)) out += D[digit];
            out += U[pos];
        }
        return out;
    };

    std::vector<int> groups;
    while (n > 0 && groups.size() < 4) {
        groups.push_back((int)(n % 10000));
        n /= 10000;
    }
    std::string out;
    bool zeroBetween = false;
    for (int i = (int)groups.size() - 1; i >= 0; i--) {
        if (groups[i] == 0) {
            if (!out.empty()) zeroBetween = true;
            continue;
        }
        if (zeroBetween || (!out.empty() && groups[i] < 1000)) {
            out += D[0];
            zeroBetween = false;
        }
        out += groupText(groups[i]);
        out += GROUP[i];
    }
    return out;
}

static std::string romanNumber(int n) {
    struct R { int v; const char *s; };
    static const R MAP[] = {{90,"XC"},{50,"L"},{40,"XL"},{10,"X"},{9,"IX"},{5,"V"},{4,"IV"},{1,"I"}};
    std::string out;
    for (auto &r : MAP) {
        while (n >= r.v) { out += r.s; n -= r.v; }
    }
    return out;
}

static bool parseDateParts(const std::string &s, int &y, int &m, int &d) {
    std::vector<int> nums;
    std::string cur;
    for (char c : s) {
        if (c >= '0' && c <= '9') cur += c;
        else if (c == '.' || c == '-' || c == '/') {
            if (cur.empty()) return false;
            nums.push_back(atoi(cur.c_str()));
            cur.clear();
        } else return false;
    }
    if (!cur.empty()) nums.push_back(atoi(cur.c_str()));
    if (nums.size() == 3) {
        y = nums[0]; m = nums[1]; d = nums[2];
    } else if (nums.size() == 1 && s.length() == 8) {
        y = atoi(s.substr(0, 4).c_str());
        m = atoi(s.substr(4, 2).c_str());
        d = atoi(s.substr(6, 2).c_str());
    } else {
        return false;
    }
    return y >= 1 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

static std::string chineseYear(int y) {
    static const char *D[] = {"零","一","二","三","四","五","六","七","八","九"};
    char buf[16];
    snprintf(buf, sizeof(buf), "%04d", y);
    std::string out;
    // 只遍历数字字符:按数组长度遍历会把 '\0' 和未初始化字节当下标,越界读指针导致崩溃
    for (char *p = buf; *p; p++) out += D[*p - '0'];
    return out;
}

static std::string chineseDayMonth(int n) {
    static const char *D[] = {"零","一","二","三","四","五","六","七","八","九"};
    if (n <= 10) return n == 10 ? "十" : D[n];
    if (n < 20) return std::string("十") + D[n % 10];
    if (n % 10 == 0) return std::string(D[n / 10]) + "十";
    return std::string(D[n / 10]) + "十" + D[n % 10];
}

static std::string capFirst(const std::string &w) {
    if (w.empty() || w[0] < 'a' || w[0] > 'z') return w;
    std::string r = w;
    r[0] = (char)(r[0] - 'a' + 'A');
    return r;
}

// v/t / v/d / v/w 的候选:当前时刻按 纯数字/数字加中文/纯中文(星期为 英文/中文)生成
static std::vector<std::string> vTimeDateWeek(const std::string &body) {
    std::vector<std::string> out;
    time_t now;
    time(&now);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char buf[48];
    if (body == "/t") {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        out.push_back(buf);
        snprintf(buf, sizeof(buf), "%02d时%02d分%02d秒", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        out.push_back(buf);
        snprintf(buf, sizeof(buf), "%s时%s分%s秒", chineseDayMonth(tmv.tm_hour).c_str(),
                 chineseDayMonth(tmv.tm_min).c_str(), chineseDayMonth(tmv.tm_sec).c_str());
        out.push_back(buf);
    } else if (body == "/d") {
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        out.push_back(buf);
        snprintf(buf, sizeof(buf), "%d年%d月%d日", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        out.push_back(buf);
        snprintf(buf, sizeof(buf), "%s年%s月%s日", chineseYear(tmv.tm_year + 1900).c_str(),
                 chineseDayMonth(tmv.tm_mon + 1).c_str(), chineseDayMonth(tmv.tm_mday).c_str());
        out.push_back(buf);
    } else if (body == "/w") {
        static const char *EN[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
        static const char *CN[] = {"星期日","星期一","星期二","星期三","星期四","星期五","星期六"};
        out.push_back(EN[tmv.tm_wday]);
        out.push_back(CN[tmv.tm_wday]);
    }
    return out;
}

#if PJOURNAL_IME_ENABLE_LIANGFEN
void IME::loadLfDict() {
    if (_lfBlob) return;
    _lfBlob = liangfen_bin_start;
    size_t total = (size_t)(liangfen_bin_end - liangfen_bin_start);
    if (total < 1354 + 16) { _lfBlob = nullptr; return; }

    // Parse index: 677 × uint16 LE
    _lfIndex.resize(INDEX_ENTRIES);
    for (int k = 0; k < INDEX_ENTRIES; k++) {
        _lfIndex[k] = (uint16_t)_lfBlob[k * 2] | ((uint16_t)_lfBlob[k * 2 + 1] << 8);
    }

    _lfRecordBase = INDEX_ENTRIES * 2;  // 1354
    _lfCount = (uint32_t)((total - _lfRecordBase) / 16);
    ESP_LOGI(IME_TAG, "Liangfen dict loaded: %u records", (unsigned)_lfCount);
}

void IME::searchLfWindow(const char *code, int len, uint32_t &lo, uint32_t &hi) {
    lo = 0; hi = _lfCount;
    if (_lfIndex.empty() || len < 1) return;
    int c0 = code[0] - 'a'; if (c0 < 0 || c0 >= 26) return;
    if (len == 1) { lo = _lfIndex[c0*26]; hi = _lfIndex[(c0+1)*26]; return; }
    int c1 = code[1] - 'a'; if (c1 < 0 || c1 >= 26) return;
    int k = c0 * 26 + c1;
    lo = _lfIndex[k]; hi = _lfIndex[k + 1];
}

bool IME::readLfCode(uint16_t i, char out[13]) {
    if (!_lfBlob || i >= _lfCount) return false;
    const uint8_t *rec = _lfBlob + _lfRecordBase + i * 16;
    int n = 0;
    for (; n < 12 && rec[n]; n++) out[n] = (char)rec[n];
    out[n] = '\0';
    return true;
}

bool IME::readLfHanzi(uint16_t i, char out[4]) {
    if (!_lfBlob || i >= _lfCount) return false;
    const uint8_t *rec = _lfBlob + _lfRecordBase + i * 16 + 12;
    out[0] = (char)rec[0]; out[1] = (char)rec[1]; out[2] = (char)rec[2]; out[3] = '\0';
    return true;
}
#endif

void IME::bumpFrequency(const std::string &code, const std::string &word, int weight) {
    ensureUserDictLoaded();
    if (recentlyDeletedWord(word)) return;
    if (weight < 1) weight = 1;
    for (auto &p : _fixedUserWords) {
        if (p.code == code && p.word == word && p.trad == _trad) return;
    }
    for (auto it = _dynamicUserWords.begin(); it != _dynamicUserWords.end(); ++it) {
        if (it->code == code && it->word == word && it->trad == _trad) {
            it->count += weight;
            markUserDictDirty(_dynamicUserDirty, USERDICT_DYNAMIC_PATH, &(*it));
            flushUserDictSaves(false);
            return;
        }
    }
    if (word.length() >= 3 && code.length() >= 1) {
        if (!confirmNewUserWordLearning(code, word, weight)) return;
        if (_dynamicUserWords.size() >= userDictHighWater(USERDICT_DYNAMIC_LIMIT)) {
            compactUserEntries(_dynamicUserWords, USERDICT_DYNAMIC_LIMIT);
            // Compaction drops entries and shifts every following index, so the maps
            // must be rebuilt; leaving the dirty flag set makes the append below a no-op.
            markUserWordIndexesDirty("compact");
        }
        _dynamicUserWords.push_back({code, word, weight, _trad, userInitialForCode(code)});
        appendUserWordIndexEntry(_dynamicUserWords.size() - 1);
        markUserDictDirty(_dynamicUserDirty, USERDICT_DYNAMIC_PATH, &_dynamicUserWords.back());
        flushUserDictSaves(false);
    }
}

bool IME::confirmNewUserWordLearning(const std::string &code, const std::string &word, int weight) {
    if (weight > 1) return true;
    for (auto it = _pendingUserWordLearns.begin(); it != _pendingUserWordLearns.end(); ++it) {
        if (it->first == code && it->second == word) {
            _pendingUserWordLearns.erase(it);
            return true;
        }
    }
    _pendingUserWordLearns.insert(_pendingUserWordLearns.begin(), {code, word});
    if (_pendingUserWordLearns.size() > 8) _pendingUserWordLearns.pop_back();
    return false;
}

// 删掉动态词库下标 i 的条目: 末尾条目顶上(swap-and-pop), 并把索引里指向末尾那条的下标
// 就地改写成 i。penalize 删词原来走 erase + markUserWordIndexesDirty, 动态词到 470 条时
// 整表重建要 40ms(实测 perf rebuild by=penalize insert=22ms sort=12ms), 而退格撤销刚上屏
// 学到的词必然触发它。
// 索引桶不重排: 桶按 count 降序, 从一个有序序列里删掉一个元素、再把另一个元素改个下标
// (它的 count 没变, 原来占的位次本来就正确), 剩下的序列依然有序。
void IME::removeDynamicUserWordAt(size_t i) {
    const size_t last = _dynamicUserWords.size() - 1;
    if (i > last) return;
    // 索引已经过期时不动它: 下标已经整体错位, 局部改写无从下手, 保持 dirty 让下次 lookup
    // 整表重建。USERDICT_DYNAMIC_LIMIT(5000) 小于 UINT16_MAX, 所以有效条目都在索引里。
    if (!_userWordIndexesDirty) {
        const uint16_t dead = (uint16_t)i;
        const uint16_t tail = (uint16_t)last;
        const bool move = (i != last);
        auto fix = [&](auto &map) {
            for (auto it = map.begin(); it != map.end(); ) {
                PsramU16Vec &bucket = it->second;
                bucket.erase(std::remove(bucket.begin(), bucket.end(), dead), bucket.end());
                if (move) {
                    for (uint16_t &v : bucket) {
                        if (v == tail) v = dead;
                    }
                }
                if (bucket.empty()) it = map.erase(it);
                else ++it;
            }
        };
        fix(_dynamicUserCodeIndex);
        fix(_dynamicUserInitialIndex);
        fix(_dynamicUserCodePrefixIndex);
        fix(_dynamicUserInitialPrefixIndex);
    }
    if (i != last) _dynamicUserWords[i] = std::move(_dynamicUserWords[last]);
    _dynamicUserWords.pop_back();
}

bool IME::penalizeUserWord(const std::string &code, const std::string &word, int weight) {
    ensureUserDictLoaded();
    if (word.empty()) return false;
    if (weight < 1) weight = 1;
    bool changed = false;
    size_t i = 0;
    while (i < _dynamicUserWords.size()) {
        UserEntry &e = _dynamicUserWords[i];
        if (e.word == word && e.trad == _trad && (code.empty() || e.code == code)) {
            if (e.count <= weight) {
                // 末尾条目顶到 i, 那一条这个循环还没看过, 下标不能前进。
                removeDynamicUserWordAt(i);
            } else {
                e.count -= weight;
                i++;
            }
            changed = true;
        } else {
            i++;
        }
    }
    if (changed) {
        _dynamicUserDirty = true;
        flushUserDictSaves(false);
    }
    return changed;
}

void IME::bumpPredictFrequency(const std::string &key, const std::string &word, bool saveNow, int weight) {
    ensureUserDictLoaded();
    if (key.empty() || word.empty()) return;
    if (!validPredictEntry(key, word)) return;
    if (rejectedPredictWord(key, word) || recentlyDeletedWord(word)) return;
    if (weight < 1) weight = 1;
    // learnPredictPairs() calls this up to 12 times per commit, and the old scan
    // walked up to USERPREDICT_LIMIT (2000) entries on every one of them. The
    // key -> entry-index map is kept valid on the append path below, so a repeat is
    // one hash lookup instead of a full-table scan.
    rebuildUserPredictIndex();
    auto bucketIt = _userPredictIndex.find(key);
    if (bucketIt != _userPredictIndex.end()) {
        for (uint16_t entryIdx : bucketIt->second) {
            if (entryIdx >= _userPredictWords.size()) continue;
            auto &p = _userPredictWords[entryIdx];
            if (p.word == word && p.trad == _trad) {
                p.count += weight;
                if (saveNow) {
                    // saveNow=true 是调用者明确要求立刻落盘(非按键路径)。
                    // IME 内部的学习路径一律传 false, 走下面的延迟登记。
                    _userPredictDirty = true;
                    flushUserDictSaves(true);
                } else {
                    markUserDictDirty(_userPredictDirty, USERPREDICT_PATH, &p);
                }
                return;
            }
        }
    }
    if (_userPredictWords.size() >= userDictHighWater(USERPREDICT_LIMIT)) {
        // 压到 LIMIT(而不是钉在 LIMIT), 下次再压要等 size 重新涨到水位线。
        compactUserEntries(_userPredictWords, USERPREDICT_LIMIT);
        // Compaction reorders and drops entries, shifting every positional index, so
        // the map cannot be repaired incrementally. Rebuilding here (rather than
        // leaving the dirty flag set) keeps the append below on the fast path.
        _userPredictIndexDirty = true;
        rebuildUserPredictIndex();
    }
    _userPredictWords.push_back({key, word, weight, _trad, ""});
    _userPredictIndex[key].push_back((uint16_t)(_userPredictWords.size() - 1));
    if (saveNow) {
        _userPredictDirty = true;
        flushUserDictSaves(true);
    } else {
        markUserDictDirty(_userPredictDirty, USERPREDICT_PATH, &_userPredictWords.back());
    }
}

bool IME::penalizePredictWord(const std::string &word, int weight) {
    ensureUserDictLoaded();
    if (word.empty()) return false;
    if (weight < 1) weight = 1;
    bool changed = false;
    for (auto it = _userPredictWords.begin(); it != _userPredictWords.end(); ) {
        if (it->word == word && it->trad == _trad) {
            if (it->count <= weight) {
                it = _userPredictWords.erase(it);
                _userPredictIndexDirty = true;
            } else {
                it->count -= weight;
                ++it;
            }
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) {
        _userPredictDirty = true;
        // 走和其它学习路径同一套延迟落盘, 避免在删除/拒绝按键上做全量 SD 写。
        flushUserDictSaves(false);
    }
    return changed;
}

bool IME::rejectedPredictWord(const std::string &key, const std::string &word) const {
    if (key.empty() || word.empty()) return false;
    for (auto &p : _userPredictRejectWords) {
        if (p.code == key && p.word == word && p.trad == _trad && p.count >= 1)
            return true;
    }
    return false;
}

void IME::rejectPredictWord(const std::string &key, const std::string &word) {
    ensureUserDictLoaded();
    if (!validPredictEntry(key, word)) return;
    penalizePredictWord(word, 6);
    for (auto &p : _userPredictRejectWords) {
        if (p.code == key && p.word == word && p.trad == _trad) {
            p.count += 1;
            _userPredictRejectDirty = true;
            flushUserDictSaves(false);
            return;
        }
    }
    if (_userPredictRejectWords.size() >= USERPREDICT_REJECT_LIMIT) {
        compactUserEntries(_userPredictRejectWords, USERPREDICT_REJECT_LIMIT);
        if (_userPredictRejectWords.size() >= USERPREDICT_REJECT_LIMIT)
            _userPredictRejectWords.pop_back();
    }
    _userPredictRejectWords.push_back({key, word, 1, _trad, ""});
    _userPredictRejectDirty = true;
    flushUserDictSaves(false);
}

void IME::learnPredictPairs(const std::string &text) {
    if (text.size() < 6) return;
    ensureUserDictLoaded();
    std::vector<std::string> chars;
    int learned = 0;
    auto learnSegment = [&]() {
        for (size_t i = 0; i + 1 < chars.size() && learned < 12; i++) {
            std::string key;
            for (size_t k = i; k < chars.size() && k <= i + 2 && learned < 12; k++) {
                key += chars[k];
                if (k + 1 >= chars.size()) break;
                std::string tail;
                for (size_t j = k + 1; j < chars.size() && j <= k + 3 && learned < 12; j++) {
                    tail += chars[j];
                    if (!noisyPredictPair(key, tail))
                        bumpPredictFrequency(key, tail, false);
                    learned++;
                }
            }
        }
        chars.clear();
    };
    size_t pos = 0;
    while (pos < text.size() && learned < 12) {
        std::string ch = utf8CharAt(text, pos);
        pos = utf8CharEnd(text, pos);
        if (!isCjkChar(ch)) {
            if (chars.size() > 1) learnSegment();
            else chars.clear();
            continue;
        }
        chars.push_back(ch);
        if (chars.size() >= 12) learnSegment();
    }
    if (chars.size() > 1 && learned < 12) learnSegment();
    if (_userPredictDirty) flushUserDictSaves(false);
}

void IME::learnAutoPhraseFromSingle(const std::string &code, const std::string &word) {
    if (code.empty() || word.empty() || word.size() > 3 ||
        !isCjkChar(word) || isWeakAutoPhraseChar(word) || recentlyDeletedWord(word)) {
        _recentSingleCommits.clear();
        return;
    }
    _recentSingleCommits.push_back({code, word});
    if (_recentSingleCommits.size() > 4)
        _recentSingleCommits.erase(_recentSingleCommits.begin());
    int n = (int)_recentSingleCommits.size();
    for (int len = 2; len <= 4 && len <= n; len++) {
        std::string phraseCode;
        std::string phraseWord;
        for (int i = n - len; i < n; i++) {
            phraseCode += _recentSingleCommits[i].first;
            phraseWord += _recentSingleCommits[i].second;
        }
        if (phraseWord.size() >= 6 && !recentlyDeletedWord(phraseWord))
            bumpFrequency(phraseCode, phraseWord);
    }
}

void IME::rememberRecentCommit(const std::string &code, const std::string &word) {
    if (word.empty() || code.empty() || recentlyDeletedWord(word)) return;
    for (auto it = _recentCommittedWords.begin(); it != _recentCommittedWords.end(); ++it) {
        if (it->first == code && it->second == word) {
            _recentCommittedWords.erase(it);
            break;
        }
    }
    _recentCommittedWords.insert(_recentCommittedWords.begin(), {code, word});
    if (_recentCommittedWords.size() > 32) _recentCommittedWords.pop_back();
    rebuildRecentBoostIndex();
}

// Indices stay ascending so recentCommitBoost() visits a word's entries in the
// same order the old linear scan did, preserving the exact first-match semantics.
void IME::rebuildRecentBoostIndex() {
    _recentBoostByWord.clear();
    for (size_t i = 0; i < _recentCommittedWords.size(); i++)
        _recentBoostByWord[_recentCommittedWords[i].second].push_back((uint8_t)i);
}

int IME::recentCommitBoost(const std::string &code, const std::string &word) const {
    if (code.empty() || word.empty()) return 0;
    auto it = _recentBoostByWord.find(word);
    if (it == _recentBoostByWord.end()) return 0;
    for (uint8_t idx : it->second) {
        const auto &item = _recentCommittedWords[idx];
        int boost = 6000 - (int)idx * 180;
        if (boost <= 0) return 0;
        if (item.first == code) return boost + 4000;
        if (item.first.size() >= code.size() &&
            strncmp(item.first.c_str(), code.c_str(), code.size()) == 0)
            return boost;
    }
    return 0;
}

void IME::appendRecentCommitCandidates(const std::string &code,
                                       const std::vector<std::string> &aliasCodes,
                                       int typedLen,
                                       bool deferPhrases,
                                       std::vector<std::pair<std::string, int>> *deferred) {
    if (code.empty() || typedLen < 2 || _recentCommittedWords.empty()) return;
    auto matchesInput = [&](const std::string &entryCode) -> bool {
        if ((int)entryCode.size() >= typedLen &&
            strncmp(entryCode.c_str(), code.c_str(), typedLen) == 0)
            return true;
        for (auto &aliasCode : aliasCodes) {
            int aliasLen = (int)aliasCode.length();
            if (aliasLen < 1) continue;
            if ((int)entryCode.size() >= aliasLen &&
                strncmp(entryCode.c_str(), aliasCode.c_str(), aliasLen) == 0)
                return true;
        }
        return false;
    };
    for (auto &item : _recentCommittedWords) {
        if (!matchesInput(item.first)) continue;
        // 单音节完整码就是某个字的编码, 多字词（含历史上以短码误学的词条）只按
        // 前缀命中时不能抢在单字前面；交给调用方在 Phase 2 之后追加。
        if (deferPhrases && utf8TextCharCount(item.second) > 1) {
            if (deferred) deferred->push_back({item.second, (int)item.first.length()});
            continue;
        }
        appendCandidate(item.second, (int)item.first.length());
        if (_all.size() >= _candidateLimit) break;
    }
}

bool IME::recentlyDeletedWord(const std::string &word) const {
    if (word.empty()) return false;
    uint32_t h = candidateHash(word);
    for (size_t i = 0; i < _recentDeletedHashes.size(); i++) {
        if (_recentDeletedHashes[i] == h && i < _recentDeletedWords.size() &&
            _recentDeletedWords[i] == word)
            return true;
    }
    return false;
}

bool IME::recentlyDeletedWordHash(uint32_t hash) const {
    if (hash == 0) return false;
    for (uint32_t h : _recentDeletedHashes) {
        if (h == hash) return true;
    }
    return false;
}

void IME::rememberDeletedWord(const std::string &word) {
    if (word.empty()) return;
    bool removedRecent = false;
    for (auto it = _recentCommittedWords.begin(); it != _recentCommittedWords.end(); ) {
        if (it->second == word) {
            it = _recentCommittedWords.erase(it);
            removedRecent = true;
        } else {
            ++it;
        }
    }
    if (removedRecent) rebuildRecentBoostIndex();
    uint32_t h = candidateHash(word);
    for (size_t i = 0; i < _recentDeletedWords.size(); i++) {
        if (_recentDeletedHashes[i] == h && _recentDeletedWords[i] == word) {
            _recentDeletedWords.erase(_recentDeletedWords.begin() + i);
            _recentDeletedHashes.erase(_recentDeletedHashes.begin() + i);
            break;
        }
    }
    _recentDeletedWords.insert(_recentDeletedWords.begin(), word);
    _recentDeletedHashes.insert(_recentDeletedHashes.begin(), h);
    if (_recentDeletedWords.size() > 16) {
        _recentDeletedWords.pop_back();
        _recentDeletedHashes.pop_back();
    }
}

void IME::rememberLastLearning(const std::string &code, const std::string &word) {
    if (code.empty() || word.empty()) return;
    _lastLearningCode = code;
    _lastLearningWord = word;
    _lastLearningContext = _lastCommitText;
    _lastLearningUs = esp_timer_get_time();
}

void IME::rememberReplacementPreference(const std::string &code, const std::string &word) {
    if (code.empty() || word.empty() || _lastRejectedWord.empty() || _lastRejectedUs == 0)
        return;
    int64_t now = esp_timer_get_time();
    if (now - _lastRejectedUs > 8000000) {
        _lastRejectedCode.clear();
        _lastRejectedWord.clear();
        _lastRejectedContext.clear();
        _lastRejectedUs = 0;
        return;
    }
    if (_lastRejectedCode == code && _lastRejectedWord != word) {
        bumpFrequency(code, word, 5);
        penalizeUserWord(code, _lastRejectedWord, 3);
        if (!_lastRejectedContext.empty())
            bumpPredictFrequency(_lastRejectedContext, word, false, 3);
        _lastRejectedCode.clear();
        _lastRejectedWord.clear();
        _lastRejectedContext.clear();
        _lastRejectedUs = 0;
    }
}

// 文档级上下文(#13)。与 contextCandidateBoost 的区别: 那个看的是"上一句结尾预测下一
// 个词", 这个看的是"整篇正文里已经出现过的词"。只加分不压制, 且上限刻意压得很小,
// 否则会变成"写什么就推什么"的自激——正文里写过的词被推到第一, 再上屏又加强它。
static const int IME_DOC_CTX_UNIT = 100;       // 每出现一次加的分
static const int IME_DOC_CTX_MAX_HITS = 4;     // 出现次数封顶, 即最高 400 分
static const int IME_DOC_CTX_PROBE = 16;       // 线性探测步数上限

uint32_t IME::docCtxHash(const char *p, size_t n) {
    // FNV-1a。返回值避开 0, 因为 0 是空槽标记。
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)p[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

void IME::rebuildDocumentContext(const std::string &text) {
    memset(_docCtxHashes, 0, sizeof(_docCtxHashes));
    memset(_docCtxCounts, 0, sizeof(_docCtxCounts));
    if (!_docCtxMode || text.empty()) return;
    auto addGram = [&](const char *p, size_t len) {
        uint32_t h = docCtxHash(p, len);
        int base = (int)(h & (uint32_t)(DOC_CTX_SLOTS - 1));
        for (int probe = 0; probe < IME_DOC_CTX_PROBE; probe++) {
            int s = (base + probe) & (DOC_CTX_SLOTS - 1);
            if (_docCtxCounts[s] == 0) {
                _docCtxHashes[s] = h;
                _docCtxCounts[s] = 1;
                return;
            }
            if (_docCtxHashes[s] == h) {
                if (_docCtxCounts[s] < 255) _docCtxCounts[s]++;
                return;
            }
        }
    };
    const size_t n = text.size();
    size_t pos = 0;
    while (pos < n) {
        if (!isCjkCodepoint(utf8CodepointAt(text, pos))) {
            pos = utf8CharEnd(text, pos);
            continue;
        }
        // 片段必须是连续 CJK: 遇到标点/拉丁字母就停, 不跨过去凑字。
        size_t end = pos;
        for (int k = 1; k <= DOC_CTX_MAX_N; k++) {
            end = utf8CharEnd(text, end);
            if (end > n) break;
            if (k >= 2) addGram(text.data() + pos, end - pos);
            if (end < n && !isCjkCodepoint(utf8CodepointAt(text, end))) break;
        }
        pos = utf8CharEnd(text, pos);
    }
}

int IME::documentContextBoost(const std::string &word) const {
    int chars = utf8TextCharCount(word);
    if (chars < 2 || chars > DOC_CTX_MAX_N) return 0;
    uint32_t h = docCtxHash(word.data(), word.size());
    int base = (int)(h & (uint32_t)(DOC_CTX_SLOTS - 1));
    for (int probe = 0; probe < IME_DOC_CTX_PROBE; probe++) {
        int s = (base + probe) & (DOC_CTX_SLOTS - 1);
        if (_docCtxCounts[s] == 0) return 0;
        if (_docCtxHashes[s] == h) {
            int hits = _docCtxCounts[s];
            if (hits > IME_DOC_CTX_MAX_HITS) hits = IME_DOC_CTX_MAX_HITS;
            return hits * IME_DOC_CTX_UNIT;
        }
    }
    return 0;
}

void IME::setDocumentContext(const std::string &text) {
    rebuildDocumentContext(text);
}

void IME::rebuildContextBoostScores() {
    if (_contextBoostScoresContext == _lastCommitText) return;
#if PJOURNAL_IME_PERF_LOG
    int64_t perfStartUs = IME_PERF_NOW();
#endif
    _contextBoostScoresContext = _lastCommitText;
    _contextBoostScores.clear();
    if (_lastCommitText.empty()) return;
    ensureUserDictLoaded();
#if PJOURNAL_IME_PERF_LOG
    int64_t perfEnsureEndUs = IME_PERF_NOW();
#endif
    rebuildUserPredictIndex();
#if PJOURNAL_IME_PERF_LOG
    int64_t perfIdxEndUs = IME_PERF_NOW();
#endif
    std::vector<std::string> keys;
    addContextTailKeys(keys, _lastCommitText);
    auto addScore = [&](const std::string &word, int score) {
        if (word.empty()) return;
        auto it = _contextBoostScores.find(word);
        if (it == _contextBoostScores.end() || it->second < score)
            _contextBoostScores[word] = score;
    };
    for (auto &key : keys) {
        int keyChars = utf8TextCharCount(key);
        if (keyChars <= 0) continue;
        auto indexIt = _userPredictIndex.find(key);
        if (indexIt != _userPredictIndex.end()) {
            for (uint16_t entryIdx : indexIt->second) {
                if (entryIdx >= _userPredictWords.size()) continue;
                const UserEntry &p = _userPredictWords[entryIdx];
                if (p.trad != _trad) continue;
                if (rejectedPredictWord(key, p.word) || recentlyDeletedWord(p.word)) continue;
                addScore(p.word, 9000 + keyChars * 900 + std::min(p.count, 1000) * 12);
            }
        }
        if (_dict.hasPredictions()) {
            ime::Im3Dictionary::PredictGroup group;
            if (_dict.findPredictGroup(key, group)) {
                for (size_t i = 0; i < group.candidates.size(); i++) {
                    if (rejectedPredictWord(key, group.candidates[i]) ||
                        recentlyDeletedWord(group.candidates[i]))
                        continue;
                    addScore(group.candidates[i], 5200 + keyChars * 650 - (int)i * 80);
                }
            }
        }
        for (auto &entry : BUILTIN_PREDICT) {
            if (key != entry.key) continue;
            for (int i = 0; entry.candidates[i]; i++) {
                if (rejectedPredictWord(key, entry.candidates[i]) ||
                    recentlyDeletedWord(entry.candidates[i]))
                    continue;
                addScore(entry.candidates[i], 3600 + keyChars * 550 - i * 60);
            }
            break;
        }
    }
#if PJOURNAL_IME_PERF_LOG
    int64_t perfTotalUs = IME_PERF_NOW() - perfStartUs;
    if (perfTotalUs >= IME_PERF_SLOW_US)
        ESP_LOGW(IME_TAG,
                 "perf ctx-rebuild predict=%u keys=%u scores=%u ensure=%lld idx=%lld loop=%lld total=%lldus ctx='%s'",
                 (unsigned)_userPredictWords.size(), (unsigned)keys.size(),
                 (unsigned)_contextBoostScores.size(),
                 (long long)(perfEnsureEndUs - perfStartUs),
                 (long long)(perfIdxEndUs - perfEnsureEndUs),
                 (long long)(IME_PERF_NOW() - perfIdxEndUs),
                 (long long)perfTotalUs, _lastCommitText.c_str());
#endif
}

int IME::contextCandidateBoost(const std::string &word) {
    if (word.empty()) return 0;
    // 文档级小加分先算: 它在没有上文(_lastCommitText 为空)时也要生效, 所以不能放到
    // 下面那个 early return 之后。取 max 而不是相加, 保证总分不超过原来那条路的量级。
    const int docBoost = documentContextBoost(word);
    if (_lastCommitText.empty()) return docBoost;
    rebuildContextBoostScores();
    auto it = _contextBoostScores.find(word);
    if (it != _contextBoostScores.end())
        return it->second > docBoost ? it->second : docBoost;
    // 逐前缀回退。用字节偏移判断 CJK, 避免给每个字分配临时 std::string——
    // 本函数在候选扫描循环里逐个调用, 短词命中时分配量很可观。
    int best = 0;
    int chars = 0;
    size_t pos = 0;
    while (pos < word.size() && chars < 4) {
        if (!isCjkCodepoint(utf8CodepointAt(word, pos))) break;
        pos = utf8CharEnd(word, pos);
        chars++;
        auto pit = _contextBoostScores.find(word.substr(0, pos));
        if (pit != _contextBoostScores.end())
            best = std::max(best, pit->second - 300);
    }
    return best > docBoost ? best : docBoost;
}

// Compares candidate hashes rather than strings so this stays allocation-free on
// the per-keystroke path. A hash collision would only grant a small boost to an
// unrelated candidate, which cannot meaningfully reorder the list.
int IME::stableCandidateBoost(const std::string &word) const {
    if (word.empty() || _stableBoostCount == 0) return 0;
    uint32_t h = candidateHash(word);
    for (int i = 0; i < _stableBoostCount; i++) {
        if (_stableBoostHashes[i] == h) return _stableBoostValues[i];
    }
    return 0;
}

void IME::rememberCandidateStability() {
    _stableBoostCount = 0;
    size_t n = std::min(_all.size(), (size_t)3);
    for (size_t i = 0; i < n; i++) {
        uint32_t h = candidateHash(_all[i]);
        bool seen = false;
        for (int j = 0; j < _stableBoostCount; j++) {
            if (_stableBoostHashes[j] == h) { seen = true; break; }
        }
        if (seen) continue;  // first occurrence keeps the highest boost, as before
        _stableBoostHashes[_stableBoostCount] = h;
        _stableBoostValues[_stableBoostCount] = (int16_t)(420 - (int)i * 12);
        _stableBoostCount++;
    }
}

void IME::logCandidateDebug(const char *stage, const std::string &word,
                            int score, int context, int stable) const {
    if (!_imeDebugLog) return;
    ESP_LOGI(IME_TAG, "rank %s code='%s' word='%s' score=%d context=%d stable=%d recent=%d",
             stage ? stage : "?", _code.c_str(), word.c_str(), score, context, stable,
             recentCommitBoost(_code, word));
}

// 无前缀快捷符号表(#14), 由 lookup 的 Phase 0 按精确整码匹配取用。表里只放没有中文
// 读法的短码, 所以"整码命中"不会劫持任何有拼音解释的码。
struct ShortcutSymbol { const char *code; const char *text; };
static const ShortcutSymbol K_SHORTCUT_SYMBOLS[] = {
    {"rmb", "￥"}, {"cny", "￥"}, {"usd", "$"},   {"eur", "€"},
    {"gbp", "£"}, {"jpy", "¥"},  {"hkd", "HK$"}, {"twd", "NT$"},
    {"krw", "₩"}, {"sgd", "S$"}, {"aud", "A$"},  {"cad", "C$"},
    {"chf", "CHF"}, {"inr", "₹"}, {"rub", "₽"}, {"thb", "฿"},
    {"btc", "₿"}, {"copy", "©"}, {"sect", "§"}, {"para", "¶"},
    {nullptr, nullptr},
};

void IME::appendShortcutSymbol(const char *code, int len) {
    for (int i = 0; K_SHORTCUT_SYMBOLS[i].code; i++) {
        if ((int)strlen(K_SHORTCUT_SYMBOLS[i].code) != len) continue;
        if (strncmp(K_SHORTCUT_SYMBOLS[i].code, code, len) != 0) continue;
        appendCandidate(K_SHORTCUT_SYMBOLS[i].text, len);
        return;
    }
}

void IME::handleHostBackspace() {
    if (_lastLearningWord.empty() || _lastLearningUs == 0) return;
    int64_t now = esp_timer_get_time();
    if (now - _lastLearningUs > 4000000) {
        _lastLearningCode.clear();
        _lastLearningWord.clear();
        _lastLearningContext.clear();
        _lastLearningUs = 0;
        return;
    }
    rememberDeletedWord(_lastLearningWord);
    penalizeUserWord(_lastLearningCode, _lastLearningWord, 3);
    penalizePredictWord(_lastLearningWord, 3);
    _lastRejectedCode = _lastLearningCode;
    _lastRejectedWord = _lastLearningWord;
    _lastRejectedContext = _lastLearningContext;
    _lastRejectedUs = now;
    _lastCommitText = _lastLearningContext;
    _lastCommitChar = lastUtf8Char(_lastCommitText);
    _lastLearningCode.clear();
    _lastLearningWord.clear();
    _lastLearningContext.clear();
    _lastLearningUs = 0;
}

void IME::rememberCommittedText(const std::string &text) {
    if (text.empty()) return;
    std::string first = utf8CharAt(text, 0);
    if (!isCjkChar(first)) {
        _lastCommitChar.clear();
        _lastCommitText.clear();
        _lastAsciiCommitUs = esp_timer_get_time();
        return;
    }
    _lastAsciiCommitUs = 0;
    std::string prevKey = !_lastCommitText.empty() ? _lastCommitText : _lastCommitChar;
    if (!prevKey.empty() && first.size() >= 3) {
        if (!noisyPredictPair(prevKey, first))
            bumpPredictFrequency(prevKey, first, false);
        std::string second = utf8CharAt(text, utf8CharEnd(text, 0));
        if (isCjkChar(second) && !noisyPredictPair(prevKey, first + second))
            bumpPredictFrequency(prevKey, first + second, false);
    }
    learnPredictPairs(text);
    if (_userPredictDirty) flushUserDictSaves(false);
    std::string last = lastUtf8Char(text);
    if (isCjkChar(last)) _lastCommitChar = last;
    else _lastCommitChar.clear();
    _lastCommitText = cjkTailText(text, 4);
}

bool IME::readCode(uint32_t i, char out[MAX_CODE_LEN + 1]) {
    return _dict.readSingleCode(i, out);
}

bool IME::readHanzi(uint32_t i, char out[HANZI_SIZE + 1]) {
    return _dict.readSingleText(i, out);
}

uint8_t IME::readRecordFlag(uint32_t i) {
    return _dict.readSingleFlag(i);
}

bool IME::hasCandidate(const std::string &text, uint32_t h) const {
    if (_candidateHashCount == _all.size()) {
        for (size_t i = 0; i < _candidateHashCount; i++) {
            if (_candidateHashes[i] == h && _all[i] == text) return true;
        }
        return false;
    }
    for (auto &e : _all) {
        if (e == text) return true;
    }
    return false;
}

// IME hot-path guardrails:
// - Do not read settings or SD files from lookup(), candidate scoring loops, or
//   appendCandidate(); snapshot options in begin() instead.
// - Do not add broad dictionary/user-dictionary scans without a bounded index,
//   budget, or compile-time/perflog-only gate.
// - Keep candidate filtering hash-first. String compares are only for confirming
//   a hash hit; repeated linear string scans show up immediately on this hardware.
// - Keep learning writes deferred/journaled. A keypress must not force a full SD
//   save or a full user-index rebuild.
void IME::clearCandidates() {
    _all.clear();
    _candidateHashCount = 0;
    _candLen.clear();
    _candidateWidths.clear();
    _predictCandidateKeys.clear();
    if (_all.capacity() > MAX_CANDIDATES * 2) _all.shrink_to_fit();
    else if (_all.capacity() < MAX_CANDIDATES / 3) _all.reserve(MAX_CANDIDATES / 3);
}

void IME::rebuildCandidateHashes() {
    if (_candidateHashCount == _all.size()) return;
    _candidateHashCount = 0;
    size_t limit = std::min(_all.size(), (size_t)MAX_CANDIDATES);
    for (size_t i = 0; i < limit; i++)
        _candidateHashes[_candidateHashCount++] = candidateHash(_all[i]);
}

bool IME::appendCandidate(const std::string &text, int candLen) {
    if (_all.size() >= _candidateLimit) return false;
    uint32_t h = candidateHash(text);
    rebuildCandidateHashes();
    if (hasCandidate(text, h)) return false;
    _all.push_back(text);
    if (_candidateHashCount < MAX_CANDIDATES)
        _candidateHashes[_candidateHashCount++] = h;
    else
        _candidateHashCount = 0;
    _candLen.push_back(candLen);
    _candidateWidths.push_back(-1);
    _predictCandidateKeys.push_back("");
    return true;
}

#if PJOURNAL_IME_ENABLE_LIANGFEN
uint8_t IME::readLfFlag(uint16_t i) {
    const uint8_t *rec = _lfBlob + _lfRecordBase + (size_t)i * 16;
    return rec[15];
}
#endif

void IME::setActive(bool on) {
    IO_PROBE("IME::setActive", on ? "on" : "off");
    if (!on) flushUserDictSaves(true);
    _active = on;
    if (on) {
        ensureUserDictLoaded();
        // Prewarm user lookup indexes before the first keystroke. Loading the user
        // dictionaries marks these maps dirty; paying the rebuild here keeps the
        // cold-start spike out of the input hot path.
        rebuildUserWordIndexes();
    }
    reset();
}

std::string IME::modeLabel() const {
    if (_deleteMode) return "[删]";
    if (_lfMode) return "[两]";
    if (_predicting) return "[联]";
    return "";
}

void IME::clearLearningContext() {
    _recentSingleCommits.clear();
    _lastCommitChar.clear();
    _lastCommitText.clear();
}

void IME::reset() {
    _code.clear();
    _predicting = false;
    _predChar.clear();
    _displayCodeDirty = true;
    clearCandidates();
    _page.clear();
    if (_page.capacity() > _pageSize * 2) _page.shrink_to_fit();
    else if (_page.capacity() < _pageSize) _page.reserve(_pageSize);
    _pageStart = 0;
    _curPage = 0;
    _pageAnchor = -1;
    _prefix.clear();
    _remainder.clear();
    _lfMode = false;
    switch (_scheme) {
    case PINYIN:    _maxCode = 63; break;
    case SHUANGPIN: _maxCode = 2; break;
    case WUBI:
    default:        _maxCode = 4; break;
    }
    _deleteMode = false;
    _vMode = false;
    _sel = 0;
    _letterSelArmed = false;
    _fixedCandidatePaging = false;
    _candidateLimit = MAX_CANDIDATES;
    _englishCompose = false;
}

void IME::setDeleteMode(bool on) {
    ensureUserDictLoaded();
    _english = false;
    reset();
    _deleteMode = on;
    if (on) lookup();
}

void IME::toggleDeleteMode() {
    setDeleteMode(!_deleteMode);
}

int IME::pinyinPrefixLen(const std::string &code) {
    int i = 0;
    while (i < (int)code.length() && code[i] >= 'a' && code[i] <= 'z') i++;
    return i;
}

void IME::searchWindow(const char *code, int len, uint32_t &lo, uint32_t &hi) {
    if (code && len > 0 && _singleWindowCacheLen == len &&
        _singleWindowCacheCode.size() == (size_t)len &&
        strncmp(_singleWindowCacheCode.c_str(), code, len) == 0) {
        lo = _singleWindowCacheLo;
        hi = _singleWindowCacheHi;
        return;
    }
    _dict.singleWindow(code, len, lo, hi);
    _singleWindowCacheCode.assign(code ? code : "", code && len > 0 ? len : 0);
    _singleWindowCacheLen = len;
    _singleWindowCacheLo = lo;
    _singleWindowCacheHi = hi;
}

void IME::wordWindowCached(const char *code, int len, size_t &lo, size_t &hi) {
    if (code && len > 0 && _wordWindowCacheLen == len &&
        _wordWindowCacheCode.size() == (size_t)len &&
        strncmp(_wordWindowCacheCode.c_str(), code, len) == 0) {
        lo = _wordWindowCacheLo;
        hi = _wordWindowCacheHi;
        return;
    }
    _dict.wordWindow(code, len, lo, hi);
    _wordWindowCacheCode.assign(code ? code : "", code && len > 0 ? len : 0);
    _wordWindowCacheLen = len;
    _wordWindowCacheLo = lo;
    _wordWindowCacheHi = hi;
}

void IME::lookup() {
    ImePerfTrace perf(_code, _all);
    rememberCandidateStability();
    clearCandidates();
    _pageStart = 0;
    _curPage = 0;
    _pageAnchor = -1;
    _maxMatchLen = 0;
    if (_prefix.length() == 0) _codeOrig = _code;
    static bool dictLoaded = false;
    if (!dictLoaded) {
        dictLoaded = true;
        ensureUserDictLoaded();
    }

    if (!_loaded || (_code.length() == 0 && !_deleteMode)) {
        perf.exitName = "empty";
        buildPage();
        return;
    }

    // 单引号编码分词: 显式按音节分段匹配(词组/补充表/用户词典)
    if (_code.find('\'') != std::string::npos) {
        int64_t t = IME_PERF_NOW();
        lookupSegmented();
        perf.segUs += IME_PERF_NOW() - t;
        perf.exitName = "segmented";
        buildPage();
        return;
    }

    int64_t setupStartUs = IME_PERF_NOW();
    const char *q = _code.c_str();
    int qlen = (int)_code.length();

    int pinyinLen = pinyinPrefixLen(_code);
    std::string pinyinCode = _code.substr(0, pinyinLen);

    // First char uppercase: treat as literal, use partial match for remainder
    if (pinyinLen == 0 && _code.length() > 0) {
        _all.push_back(_code.substr(0, 1));
        _candLen.push_back(0);
        _candidateWidths.push_back(-1);
        _predictCandidateKeys.push_back("");
        _partialStart = 0;
        _remainder = _code.substr(1);
        perf.setupUs += IME_PERF_NOW() - setupStartUs;
        perf.exitName = "literal";
        buildPage();
        return;
    }

    q = pinyinCode.c_str();
    qlen = pinyinLen;
    static std::string cachedMetaCode;
    static std::string cachedMetaFuzzy;
    static std::vector<std::string> cachedAliasCodes;
    static ime::PinyinSplit cachedPrimarySplit;
    const std::string &fuzzyCfg = _fuzzyConfigCache;
    int64_t metaStartUs = IME_PERF_NOW();
    if (cachedMetaCode != pinyinCode || cachedMetaFuzzy != fuzzyCfg) {
        cachedMetaCode = pinyinCode;
        cachedMetaFuzzy = fuzzyCfg;
        cachedAliasCodes = alternateInputCodes(pinyinCode, fuzzyCfg);
        cachedPrimarySplit = ime::PinyinEngine::primarySplit(pinyinCode, true);
    }
    const std::vector<std::string> &aliasCodes = cachedAliasCodes;
    perf.metaUs += IME_PERF_NOW() - metaStartUs;
    // Sample the dirty flag before the call: it is rebuildUserWordIndexes()'s own
    // entry condition, so it records whether this keystroke actually paid a rebuild.
    perf.rebuilt = _userWordIndexesDirty;
    int64_t rebuildStartUs = IME_PERF_NOW();
    rebuildUserWordIndexes();
    perf.rebuildUs += IME_PERF_NOW() - rebuildStartUs;
    bool hasVowel = false;
    for (int i = 0; i < qlen; i++) {
        if (strchr("aeiouv", q[i])) { hasVowel = true; break; }
    }
    const ime::PinyinSplit &primarySplit = cachedPrimarySplit;
    bool incompletePinyinInput = false;
    if (!primarySplit.tokens.empty()) {
        incompletePinyinInput = primarySplit.tokens.back().partial;
    }
    _fixedCandidatePaging = (!hasVowel && qlen <= 2) || incompletePinyinInput;
    if (incompletePinyinInput) {
        _candidateLimit = IME_PARTIAL_PINYIN_CANDIDATE_LIMIT;
    } else if (_fixedCandidatePaging) {
        _candidateLimit = IME_SHORT_CONSONANT_CANDIDATE_LIMIT;
    } else {
        _candidateLimit = IME_FAST_CANDIDATE_LIMIT;
    }
    perf.setupUs += IME_PERF_NOW() - setupStartUs;
    perf.hasVowel = hasVowel;
    perf.incomplete = incompletePinyinInput;
    perf.fixedPaging = _fixedCandidatePaging;
    perf.limit = _candidateLimit;

#if PJOURNAL_IME_ENABLE_LIANGFEN
    if (_lfMode && _lfBlob) {
        // 'u' 是两分输入的前缀, 被 handleKey 吞掉而不进 _code, 所以快捷表里唯一以 u
        // 开头的 usd 拿不到精确整码匹配。这里把那个 'u' 补回来再查一次。
        if (qlen >= 2 && qlen <= 3) {
            std::string fullCode = "u";
            fullCode.append(q, qlen);
            appendShortcutSymbol(fullCode.c_str(), (int)fullCode.length());
        }
        uint32_t llo, lhi;
        searchLfWindow(q, qlen, llo, lhi);
        while (llo < lhi) {
            uint32_t mid = llo + (lhi - llo) / 2;
            char code[13]; if (!readLfCode(mid, code)) break;
            if (strncmp(code, q, qlen) < 0) llo = mid + 1;
            else lhi = mid;
        }
        for (uint32_t i = llo; i < _lfCount && _all.size() < IME_FAST_CANDIDATE_LIMIT; i++) {
            char code[13]; if (!readLfCode(i, code)) break;
            if (strncmp(code, q, qlen) != 0) break;
            uint8_t f = readLfFlag(i);
            if (f & (_trad ? 0x01 : 0x02)) continue;
            char hz[4]; if (!readLfHanzi(i, hz)) break;
            appendCandidate(std::string(hz), 0);
        }
        buildPage();
        return;
    }
#endif

    if (_deleteMode) {
        int64_t t = IME_PERF_NOW();
        RankedList userMatches;
        auto codeMatchesDelete = [&](const std::string &entryCode) -> bool {
            if (qlen == 0 || userCodeMatchesPrefix(entryCode, q, qlen)) return true;
            for (auto &aliasCode : aliasCodes) {
                if (!userLookupAliasPreciseEnough(aliasCode, qlen)) continue;
                if (userCodeMatchesPrefix(entryCode, aliasCode.c_str(), (int)aliasCode.length())) return true;
            }
            return false;
        };
        std::vector<uint16_t> deleteIndices;
        if (qlen > 0) {
            addUserLookupIndexMatches(deleteIndices, _dynamicUserCodeIndex,
                                      _dynamicUserCodePrefixIndex, q, qlen);
            for (auto &aliasCode : aliasCodes)
            {
                if (!userLookupAliasPreciseEnough(aliasCode, qlen)) continue;
                addUserLookupIndexMatches(deleteIndices, _dynamicUserCodeIndex,
                                          _dynamicUserCodePrefixIndex,
                                          aliasCode.c_str(), (int)aliasCode.length());
            }
        }
        auto scanDeleteEntry = [&](const UserEntry &p) {
            if (p.trad != _trad) return;
            if (codeMatchesDelete(p.code)) userMatches.add(p.word, 0, p.count, 0);
        };
        if (qlen == 0) {
            for (auto &p : _dynamicUserWords) scanDeleteEntry(p);
        } else {
            for (uint16_t entryIdx : deleteIndices) {
                if (entryIdx >= _dynamicUserWords.size()) continue;
                scanDeleteEntry(_dynamicUserWords[entryIdx]);
            }
        }
        userMatches.sort();
        for (auto &m : userMatches.items) {
            appendCandidate(m.word, 0);
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
        }
        perf.userUs += IME_PERF_NOW() - t;
        perf.exitName = "delete";
        buildPage();
        return;
    }

    // Phase 0: 无前缀快捷符号(#14), 精确整码匹配。表里全是没有拼音读法的短码, 所以
    // "整码命中"本身就安全——不会被任何有拼音解释的码触发。必须排在各相位之前: 放在
    // 最后追加时 Phase 8 的逐字匹配已经用首字母的单字占满首屏, 用户看不到符号。
    if (qlen >= 3 && qlen <= 4) appendShortcutSymbol(q, qlen);

    // Phase 0b: 整句覆盖。长全拼串前面的相位只会给出首音节单字, 这里把整句作为首选
    // 候选放在最前, 后面的相位照常追加。
    if (_sentenceMode && _scheme == PINYIN && hasVowel && !incompletePinyinInput &&
        _dict.hasWords() && qlen >= IME_SENTENCE_MIN_LEN && qlen <= IME_SENTENCE_MAX_LEN &&
        (int)primarySplit.tokens.size() >= IME_SENTENCE_MIN_TOKENS) {
        int64_t t = IME_PERF_NOW();
#if PJOURNAL_IME_PERF_LOG
        size_t before = _all.size();
#endif
        appendSentenceCandidates(q, qlen);
        perf.sentenceUs += IME_PERF_NOW() - t;
#if PJOURNAL_IME_PERF_LOG
        // 整句相位单独用低阈值探针: 三五毫秒不会触发 12ms 的总日志, 但那正是
        // 需要盯着看的数字。
        if (perf.sentenceUs >= IME_SENTENCE_PERF_LOG_US) {
            // collect = total - dp - emit(sentenceUs 里的其余部分: 逐 pos 调 collectSentenceArcs
            // 的函数开销 + 整句/词弧以外的杂项)。
            ESP_LOGW(IME_TAG,
                     "perf sentence code='%s' total=%lldus arcs=%u nodes=%u groups=%d added=%u "
                     "word=%lld single=%lld user=%lld dp=%lld emit=%lld "
                     "seek=%d syl=%d rec=%d ub=%d",
                     _code.c_str(), (long long)perf.sentenceUs,
                     (unsigned)_sentenceArcs.size(), (unsigned)_sentenceNodes.size(),
                     _sentenceGroupsScanned, (unsigned)(_all.size() - before),
                     (long long)g_sentencePerf.wordArcUs,
                     (long long)g_sentencePerf.singleArcUs,
                     (long long)g_sentencePerf.userArcUs,
                     (long long)g_sentencePerf.dpUs,
                     (long long)g_sentencePerf.emitUs,
                     g_sentencePerf.seekCalls, g_sentencePerf.sylProbes,
                     g_sentencePerf.singleRecords, g_sentencePerf.userBucketHits);
        }
#endif
    }

    // Phase 1: user dict single chars — highest priority (phrases emitted in Phase 3)
    RankedList userWordFreq;
    RankedList userPrefixWordFreq;
    RankedList userExactWordFreq;
    {
        int64_t t = IME_PERF_NOW();
        RankedList userSingleFreq;
        bool collectUserPhrases = hasVowel && !incompletePinyinInput && qlen >= 3;
        bool skipBroadConsonantUserScan = _fixedCandidatePaging && !hasVowel && qlen <= 2;
        bool skipSingleSyllableUserScan = hasVowel && primarySplit.tokens.size() <= 1 && qlen >= 3;
        auto scanUserWords = [&](const std::vector<UserEntry> &entries,
                                 const UserCodeIndex &index,
                                 const UserPrefixIndex &prefixIndex,
                                 int sourceRank) {
        std::vector<uint16_t> indices;
        int scanLimit = _fixedCandidatePaging ? IME_MAX_USER_FIXED_SCAN : IME_MAX_USER_PREFIX_SCAN;
        addUserLookupIndexMatches(indices, index, prefixIndex, q, qlen, scanLimit);
        for (auto &aliasCode : aliasCodes)
        {
            if ((int)indices.size() >= scanLimit) break;
            if (!userLookupAliasPreciseEnough(aliasCode, qlen)) continue;
            addUserLookupIndexMatches(indices, index, prefixIndex,
                                      aliasCode.c_str(), (int)aliasCode.length(),
                                      scanLimit);
        }
        int scanned = 0;
        for (uint16_t entryIdx : indices) {
            if (scanned++ >= scanLimit) break;
            if (entryIdx >= entries.size()) continue;
            auto &p = entries[entryIdx];
            if (p.trad != _trad) continue;
            bool singleWord = p.word.length() <= 3;
            if (!singleWord && !collectUserPhrases) continue;
            std::string matchedCode;
            bool matched = userCodeMatchesPrefix(p.code, q, qlen, &matchedCode);
            for (auto &aliasCode : aliasCodes) {
                if (matched) break;
                if (!userLookupAliasPreciseEnough(aliasCode, qlen)) continue;
                matched = userCodeMatchesPrefix(p.code, aliasCode.c_str(),
                                                (int)aliasCode.length(), &matchedCode);
            }
            if (!matched) continue;
            int score = userCandidateScore(matchedCode, p.count, qlen);
            score += recentCommitBoost(matchedCode, p.word);
            // Single chars get the context boost too: "type a word, then its first
            // letter" is where a learned collocation should re-rank the first page,
            // and the dictionary phases for the same code (Phase 4c) already do.
            int ctxBoost = contextCandidateBoost(p.word);
            int stableBoost = stableCandidateBoost(p.word);
            score += ctxBoost + stableBoost;
            logCandidateDebug("user", p.word, score, ctxBoost, stableBoost);
            bool exactCodeMatch = pinyinCodeEqualsAny(matchedCode, pinyinCode, aliasCodes);
            if (singleWord) {
                // single char
                userSingleFreq.add(p.word, 0, score, sourceRank);
            } else {
                // phrase
                auto &target = exactCodeMatch ? userWordFreq : userPrefixWordFreq;
                target.add(p.word, 0, score, sourceRank);
                if ((int)target.size() > IME_MAX_USER_PHRASE_KEEP) {
                    target.sort();
                    target.truncate(IME_MAX_USER_PHRASE_KEEP);
                }
                if (exactCodeMatch) {
                    userExactWordFreq.add(p.word, qlen, score, sourceRank);
                    if ((int)userExactWordFreq.size() > IME_MAX_USER_PHRASE_KEEP) {
                        userExactWordFreq.sort();
                        userExactWordFreq.truncate(IME_MAX_USER_PHRASE_KEEP);
                    }
                }
            }
        }
        };
        if (!skipBroadConsonantUserScan && !skipSingleSyllableUserScan) {
            int64_t scanT = IME_PERF_NOW();
            scanUserWords(_fixedUserWords, _fixedUserCodeIndex, _fixedUserCodePrefixIndex, 30);
            perf.userScanFixedUs += IME_PERF_NOW() - scanT;
            scanT = IME_PERF_NOW();
            scanUserWords(_dynamicUserWords, _dynamicUserCodeIndex, _dynamicUserCodePrefixIndex, 20);
            perf.userScanDynUs += IME_PERF_NOW() - scanT;
            userSingleFreq.sort();
            for (auto &f : userSingleFreq.items) {
                appendCandidate(f.word, f.candLen);
                if (_all.size() >= _candidateLimit) break;
            }
        }
        perf.userUs += IME_PERF_NOW() - t;
        if (_all.size() >= _candidateLimit) { perf.exitName = "user-single-limit"; buildPage(); return; }
    }

    // Frequently selected full-code phrases should not be buried behind many single chars.
    if (hasVowel && !incompletePinyinInput && primarySplit.tokens.size() > 1 &&
        !userExactWordFreq.empty()) {
        int64_t t = IME_PERF_NOW();
        userExactWordFreq.sort();
        int promoted = 0;
        for (auto &f : userExactWordFreq.items) {
            if (appendCandidate(f.word, f.candLen) && ++promoted >= 4) break;
            if (_all.size() >= _candidateLimit) break;
        }
        perf.userPhraseUs += IME_PERF_NOW() - t;
        if (_all.size() >= _candidateLimit) { perf.exitName = "user-exact-phrase-limit"; buildPage(); return; }
    }

    // Long full-pinyin input benefits from exact phrase promotion before the
    // broad single-character scan. This keeps "shurufa" and longer diary-style
    // phrases from being buried behind many one-character candidates.
    if (hasVowel && !incompletePinyinInput && primarySplit.tokens.size() > 1 &&
        qlen >= 4 && _dict.hasWords() &&
        _all.size() < _candidateLimit) {
        int64_t t = IME_PERF_NOW();
        RankedList exactPhraseMatches;
        const uint8_t *wordData = _dict.wordData();
        auto collectExactPhrase = [&](const char *scanCode, int scanLen, bool aliasScan) {
            if (!scanCode || scanLen < 4) return;
            size_t wlo = 0, whi = _dict.wordDataSize();
            wordWindowCached(scanCode, scanLen, wlo, whi);
            // 精确匹配最多只可能命中一组: seek 到首个 >= scanCode 的组, 不相等就说明不存在。
            int ignored = 0;
            size_t wpos = _dict.wordGroupSeek(wlo, whi, scanCode, scanLen, ignored);
            if (wpos < whi) {
                uint8_t cl = wordData[wpos];
                const char *wc = (const char *)wordData + wpos + 1;
                size_t next = wpos + 1 + cl;
                if (cl != 0 && wpos + 1 + cl <= whi && next < whi &&
                    (int)cl == scanLen && memcmp(wc, scanCode, (size_t)scanLen) == 0) {
                    uint8_t n = wordData[next++];
                    for (uint8_t j = 0; j < n && next < whi; j++) {
                        uint8_t wl = wordData[next++];
                        if (wl == 0 || next + wl + 1 > whi) break;
                        uint8_t wf = wordData[next + wl];
                        std::string w((const char *)wordData + next, wl);
                        if (wordVisible(_trad, w, wf)) {
                            int consumedLen = aliasScan ? qlen : scanLen;
                            int ctxBoost = contextCandidateBoost(w);
                            int stableBoost = stableCandidateBoost(w);
                            int score = phraseCandidateScore(w, scanLen, scanLen,
                                                             (int)primarySplit.tokens.size()) + 2000
                                      + recentCommitBoost(std::string(scanCode, scanLen), w)
                                      + ctxBoost + stableBoost;
                            logCandidateDebug("exact-phrase", w, score, ctxBoost, stableBoost);
                            exactPhraseMatches.add(w, consumedLen, score, 15);
                        }
                        next += wl + 1;
                    }
                }
            }
        };
        collectExactPhrase(q, qlen, false);
        for (auto &aliasCode : aliasCodes)
            collectExactPhrase(aliasCode.c_str(), (int)aliasCode.length(), true);
        exactPhraseMatches.sort();
        int promoted = 0;
        for (auto &m : exactPhraseMatches.items) {
            if (appendCandidate(m.word, m.candLen)) promoted++;
            if (promoted >= 6 || _all.size() >= _candidateLimit) break;
        }
        perf.userPhraseUs += IME_PERF_NOW() - t;
        if (_all.size() >= _candidateLimit) { perf.exitName = "exact-phrase-limit"; buildPage(); return; }
    }

    // 单音节完整码(单字编码)下, 最近上屏的多字词按前缀命中时先压住, 等 Phase 2
    // 单字全部追加后再补, 避免"打 fan 时翻盖排第一"。
    bool deferRecentPhrases = hasVowel && primarySplit.tokens.size() <= 1;
    std::vector<std::pair<std::string, int>> deferredRecentPhrases;
    {
        int64_t t = IME_PERF_NOW();
        appendRecentCommitCandidates(pinyinCode, aliasCodes, qlen, deferRecentPhrases,
                                     &deferredRecentPhrases);
        perf.recentUs += IME_PERF_NOW() - t;
    }
    if (_all.size() >= _candidateLimit) { perf.exitName = "recent-limit"; buildPage(); return; }

    // Phase 2: single char prefix match (dictionary)
    {
    int64_t t = IME_PERF_NOW();
    if (hasVowel) {
        appendScoredSingleChars(q, qlen, IME_MAX_SINGLE_RECORD_SCAN,
                                /*codeLenFromRecord=*/true, 0, _candidateLimit);
    }
    if (!hasVowel && _all.size() < _candidateLimit) {
        std::string fallback = ime::PinyinEngine::singleKeyFallbackSyllable(pinyinCode);
        if (!fallback.empty()) {
            // zh/ch/sh 的单字展开会占满整个短码预算, 先把槽位留给简码阶段。
            size_t cap = _candidateLimit;
            if (qlen >= 2 && cap > IME_SHORTCUT_RESERVE) cap -= IME_SHORTCUT_RESERVE;
            appendSingleCharCandidates(fallback, qlen, cap);
        }
    }
    if (hasVowel && _all.size() < _candidateLimit) {
        std::string alias = zeroInitialAlias(pinyinCode);
        if (!alias.empty()) appendSingleCharCandidates(alias, qlen);
        for (auto &aliasCode : aliasCodes) {
            if (_all.size() >= _candidateLimit) break;
            appendSingleCharCandidates(aliasCode, qlen);
        }
    }
    perf.singleUs += IME_PERF_NOW() - t;
    }
    if (_all.size() >= _candidateLimit) { perf.exitName = "single-limit"; buildPage(); return; }

    // 被压住的"最近上屏词组"在单字之后补上, 与 seg/词典词组的位置一致。
    for (auto &item : deferredRecentPhrases) {
        appendCandidate(item.first, item.second);
        if (_all.size() >= _candidateLimit) break;
    }

    // 补充词典表分段匹配: xian/xi'an/xi'a -> 西安, anguang -> 暗光。
    // 拼音段解析由独立引擎负责, 这里仍只关心候选生成和去重。
    if (!incompletePinyinInput && hasVowel && qlen >= IME_SEG_TABLE_MIN_LEN && _all.size() < IME_FAST_CANDIDATE_LIMIT) {
        int64_t t = IME_PERF_NOW();
        std::vector<ime::PinyinSplit> splits = ime::PinyinEngine::splitVariants(pinyinCode, true, 6);
        std::vector<ime::PinyinSplit> aliasSplits;
        for (auto &aliasCode : aliasCodes) {
            std::vector<ime::PinyinSplit> moreSplits = ime::PinyinEngine::splitVariants(aliasCode, true, 4);
            aliasSplits.insert(aliasSplits.end(), moreSplits.begin(), moreSplits.end());
        }
        perf.segSplitUs += IME_PERF_NOW() - t;
        int64_t matchStartUs = IME_PERF_NOW();
        std::vector<uint16_t> segIndices;
        addSegPrefixCandidates(segIndices, SEG_CODE_ORDER, SEG_CODE_INDEX, q, qlen);
        for (auto &aliasCode : aliasCodes) {
            addSegPrefixCandidates(segIndices, SEG_CODE_ORDER, SEG_CODE_INDEX,
                                   aliasCode.c_str(), (int)aliasCode.length());
        }
        RankedList segMatches;
        for (uint16_t segIdx : segIndices) {
            int i = segIdx;
            int matchedLen = 0;
            auto matchSplits = [&](const std::vector<ime::PinyinSplit> &variants) -> int {
            for (auto &split : variants) {
                int typedCodeLen = pinyinJoinedLength(split.tokens);
                int entryCodeLen = (int)strlen(SEG_TABLE[i].code);
                if (typedCodeLen > entryCodeLen) continue;
                if (!pinyinTokensMatchCodePrefix(split.tokens, SEG_TABLE[i].code, entryCodeLen)) continue;
                if (pinyinSegmentsMatchText(split.tokens, SEG_TABLE[i].syllables))
                    return typedCodeLen;
            }
            return 0;
            };
            matchedLen = matchSplits(splits);
            if (matchedLen == 0 && !aliasSplits.empty())
                matchedLen = matchSplits(aliasSplits);
            if (matchedLen == 0) continue;
            std::string w = SEG_TABLE[i].word;
            int chars = utf8TextCharCount(w);
            int entryCodeLen = (int)strlen(SEG_TABLE[i].code);
            if (!phraseMatureForTyped(entryCodeLen, matchedLen, chars)) continue;
            int score = phraseCandidateScore(w, entryCodeLen, matchedLen, SEG_TABLE[i].syllableCount);
            score += recentCommitBoost(SEG_TABLE[i].code, w);
            int ctxBoost = contextCandidateBoost(w);
            int stableBoost = stableCandidateBoost(w);
            score += ctxBoost + stableBoost;
            logCandidateDebug("seg", w, score, ctxBoost, stableBoost);
            segMatches.add(w, entryCodeLen, score, 10);
        }
        perf.segMatchUs += IME_PERF_NOW() - matchStartUs;
        int64_t sortStartUs = IME_PERF_NOW();
        segMatches.sort();
        for (auto &m : segMatches.items) {
            if (appendCandidate(m.word, m.candLen) && m.candLen > _maxMatchLen)
                _maxMatchLen = m.candLen;
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
        }
        perf.segSortUs += IME_PERF_NOW() - sortStartUs;
        perf.segUs += IME_PERF_NOW() - t;
    }
    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) { perf.exitName = "seg-limit"; buildPage(); return; }

    // Phase 3: user dict phrases — after dictionary single chars, before dictionary phrases
    {
        int64_t t = IME_PERF_NOW();
        userWordFreq.sort();
        for (auto &f : userWordFreq.items) {
            appendCandidate(f.word, f.candLen);
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
        }
        perf.userPhraseUs += IME_PERF_NOW() - t;
        if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) { perf.exitName = "user-phrase-limit"; buildPage(); return; }
    }
    size_t p4Start = _all.size();  // 词典词组排序起点(不含用户词组)

    // Phase 4: phrase prefix match (word dictionary)
    if (!incompletePinyinInput && hasVowel && qlen >= IME_PHRASE_PREFIX_MIN_LEN && _dict.hasWords()) {
        int64_t t = IME_PERF_NOW();
        const uint8_t *wordData = _dict.wordData();
        auto scanPhrasePrefix = [&](const char *scanCode, int scanLen, bool aliasScan) {
            if (!scanCode || scanLen < IME_PHRASE_PREFIX_MIN_LEN) return;
            size_t wlo = 0, whi = _dict.wordDataSize();
            wordWindowCached(scanCode, scanLen, wlo, whi);
            // 命中组是从首个 >= scanCode 的组开始的一段连续前缀组, seek 直接跳到段首。
            // scanLen==1 时窗口横跨 26 个桶, 建检查点索引不划算, 退回桶首顺扫。
            int ignored = 0;
            size_t wpos = (scanLen >= 2)
                              ? _dict.wordGroupSeek(wlo, whi, scanCode, scanLen, ignored)
                              : wlo;
            int safety = 0;
            int scanBudget = IME_MAX_PHRASE_GROUP_SCAN;
            if (scanLen >= 10) scanBudget = 20000;
            else if (scanLen >= 8) scanBudget = 10000;
            else if (scanLen >= 6) scanBudget = 3000;
            while (wpos < whi && _all.size() < IME_FAST_CANDIDATE_LIMIT && safety++ < scanBudget) {
                uint8_t cl = wordData[wpos];
                if (cl == 0 || wpos + 1 + cl > whi) break;
                const char *wc = (const char *)wordData + wpos + 1;
                size_t next = wpos + 1 + cl;
                if (next >= whi) break;
                uint8_t n = wordData[next++];
                int cmpLen = std::min((int)cl, scanLen);
                int cmp = strncmp(wc, scanCode, cmpLen);
                if (cmp > 0) break;
                bool groupMatch = (cmp == 0 && (int)cl >= scanLen &&
                                   strncmp(wc, scanCode, scanLen) == 0);
                for (uint8_t j = 0; j < n && next < whi; j++) {
                    uint8_t wl = wordData[next++];
                    if (wl == 0 || next + wl + 1 > whi) {
                        next = whi;
                        break;
                    }
                    uint8_t wf = wordData[next + wl];
                    if (groupMatch) {
                        std::string w((const char *)wordData + next, wl);
                        int chars = utf8TextCharCount(w);
                        if (!phraseMatureForTyped((int)cl, scanLen, chars)) {
                            next += wl + 1;
                            continue;
                        }
                        int consumedLen = aliasScan ? qlen : (int)cl;
                        if (wordVisible(_trad, w, wf) && appendCandidate(w, consumedLen)) {
                            if (cl > _maxMatchLen) _maxMatchLen = cl;
                        }
                    }
                    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) {
                        next += wl + 1;
                        break;
                    }
                    next += wl + 1;
                }
                wpos = next;
            }
        };
        scanPhrasePrefix(q, qlen, false);
        for (auto &aliasCode : aliasCodes) {
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
            scanPhrasePrefix(aliasCode.c_str(), (int)aliasCode.length(), true);
        }
        perf.phraseUs += IME_PERF_NOW() - t;
    }
    // Sort Phase 4 entries by exactness, consumed length, and syllable-count closeness.
    {
        int64_t t = IME_PERF_NOW();
        size_t p4End = _all.size();
        size_t p4Count = p4End - p4Start;
        if (p4Count > 1) {
            std::vector<int> order(p4Count);
            for (size_t i = 0; i < order.size(); i++) order[i] = (int)(p4Start + i);
            std::stable_sort(order.begin(), order.end(),
                [this, qlen, &primarySplit](int a, int b) {
                    int syllables = (int)primarySplit.tokens.size();
                    int scoreA = phraseCandidateScore(_all[a], _candLen[a], qlen, syllables)
                               + contextCandidateBoost(_all[a])
                               + stableCandidateBoost(_all[a]);
                    int scoreB = phraseCandidateScore(_all[b], _candLen[b], qlen, syllables)
                               + contextCandidateBoost(_all[b])
                               + stableCandidateBoost(_all[b]);
                    return scoreA > scoreB;
                });
            std::vector<std::string> sortedAll(_all.begin(), _all.begin() + p4Start);
            std::vector<int> sortedLen(_candLen.begin(), _candLen.begin() + p4Start);
            std::vector<int> sortedWidths(_candidateWidths.begin(), _candidateWidths.begin() + p4Start);
            std::vector<std::string> sortedKeys(_predictCandidateKeys.begin(), _predictCandidateKeys.begin() + p4Start);
            sortedAll.reserve(_all.size());
            sortedLen.reserve(_candLen.size());
            sortedWidths.reserve(_candidateWidths.size());
            sortedKeys.reserve(_predictCandidateKeys.size());
            for (int i : order) {
                sortedAll.push_back(std::move(_all[i]));
                sortedLen.push_back(_candLen[i]);
                sortedWidths.push_back(i < (int)_candidateWidths.size() ? _candidateWidths[i] : -1);
                sortedKeys.push_back(i < (int)_predictCandidateKeys.size() ? std::move(_predictCandidateKeys[i]) : "");
            }
            _all.swap(sortedAll);
            _candLen.swap(sortedLen);
            _candidateWidths.swap(sortedWidths);
            _predictCandidateKeys.swap(sortedKeys);
        }
        perf.phraseSortUs += IME_PERF_NOW() - t;
    }
    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) { perf.exitName = "phrase-limit"; buildPage(); return; }

    // Phase 4b: longer user phrases that only prefix-match the current input.
    // Exact user phrases stay early; prefix-only phrases must not bury dictionary exact matches.
    if (!userPrefixWordFreq.empty()) {
        int64_t t = IME_PERF_NOW();
        userPrefixWordFreq.sort();
        for (auto &f : userPrefixWordFreq.items) {
            appendCandidate(f.word, f.candLen);
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
        }
        perf.userPhraseUs += IME_PERF_NOW() - t;
    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) { perf.exitName = "user-prefix-phrase-limit"; buildPage(); return; }
    }

    // Phase 4c: curated supplemental phrases for shorthand initials.
    bool curatedInitialFilled = false;
    if (!hasVowel && qlen >= 2 && _all.size() < _candidateLimit) {
        int64_t t = IME_PERF_NOW();
        RankedList segInitFreq;
        std::vector<uint16_t> segIndices;
        addSegPrefixCandidates(segIndices, SEG_INITIAL_ORDER, SEG_INITIAL_INDEX, q, qlen);
        addSegPrefixCandidates(segIndices, SEG_COMPACT_INITIAL_ORDER, SEG_COMPACT_INITIAL_INDEX, q, qlen);
        int64_t dedupEndUs = IME_PERF_NOW();
        int64_t boostUs = 0;
        for (uint16_t segIdx : segIndices) {
            int i = segIdx;
            const char *init = SEG_TABLE[i].initial;
            const char *compactInit = SEG_TABLE[i].compactInitial;
            int initLen = (int)strlen(init);
            int compactInitLen = (int)strlen(compactInit);
            bool match = initLen >= qlen && strncmp(init, q, qlen) == 0;
            bool compactMatch = compactInitLen >= qlen && strncmp(compactInit, q, qlen) == 0;
            if (!match && !compactMatch) continue;
            int matchedInitLen = match ? initLen : compactInitLen;
            int chars = utf8TextCharCount(SEG_TABLE[i].word);
            if (!initialPhraseMatureForTyped(matchedInitLen, qlen, chars)) continue;
            int score = initialPhraseCandidateScoreFromLength(matchedInitLen, qlen, SEG_TABLE[i].word);
            if (matchedInitLen == qlen) score += 5000;
            if (compactMatch) score += 500;
            if (chars >= 2) score += chars;
            if (matchedInitLen > qlen) score -= std::min(6000, (matchedInitLen - qlen) * 900);
            int64_t boostStartUs = IME_PERF_NOW();
            int ctxBoost = contextCandidateBoost(SEG_TABLE[i].word);
            int stableBoost = stableCandidateBoost(SEG_TABLE[i].word);
            boostUs += IME_PERF_NOW() - boostStartUs;
            score += ctxBoost + stableBoost;
            logCandidateDebug("seg-initial", SEG_TABLE[i].word, score, ctxBoost, stableBoost);
            segInitFreq.add(SEG_TABLE[i].word, qlen, score, compactMatch ? 11 : 10);
        }
        int64_t scanEndUs = IME_PERF_NOW();  // Phase 4c scan ends here; sort follows
        perf.segInitDedupUs += dedupEndUs - t;
        perf.segInitBoostUs += boostUs;
        perf.segInitRestUs += (scanEndUs - dedupEndUs) - boostUs;
        perf.segInitUs += scanEndUs - t;
        int64_t sortStartUs = IME_PERF_NOW();
        segInitFreq.sort();
        for (auto &f : segInitFreq.items) {
            if (appendCandidate(f.word, f.candLen)) curatedInitialFilled = true;
            if (_all.size() >= _candidateLimit) break;
        }
        perf.segInitSortUs += IME_PERF_NOW() - sortStartUs;
        perf.userInitialUs += IME_PERF_NOW() - t;
        if (_all.size() >= _candidateLimit) { perf.exitName = "seg-initial-limit"; buildPage(); return; }
    }

    // Phase 5: user dict initial match
    if (!hasVowel && qlen >= IME_USER_INITIAL_MIN_LEN &&
        (_fixedUserWords.size() > 0 || _dynamicUserWords.size() > 0)) {
        int64_t t = IME_PERF_NOW();
        RankedList userInitFreq;
        auto scanInitialWords = [&](const std::vector<UserEntry> &entries,
                                    const UserCodeIndex &index,
                                    const UserPrefixIndex &prefixIndex) {
        std::vector<uint16_t> indices;
        addUserLookupIndexMatches(indices, index, prefixIndex, q, qlen);
        for (uint16_t entryIdx : indices) {
            if (entryIdx >= entries.size()) continue;
            auto &p = entries[entryIdx];
            if (p.trad != _trad) continue;
            if (p.code.find('\'') != std::string::npos) continue;  // 撇号码只在分词路径匹配
            const std::string &init = p.initial;
            if ((int)init.length() >= qlen && strncmp(init.c_str(), q, qlen) == 0) {
                int score = p.count * 8 + (((int)init.length() == qlen) ? 100000 : std::max(0, 64 - ((int)init.length() - qlen)));
                score += recentCommitBoost(p.code, p.word);
                int ctxBoost = contextCandidateBoost(p.word);
                int stableBoost = stableCandidateBoost(p.word);
                score += ctxBoost + stableBoost;
                logCandidateDebug("user-initial", p.word, score, ctxBoost, stableBoost);
                userInitFreq.add(p.word, 0, score, 0);
            }
        }
        };
        scanInitialWords(_fixedUserWords, _fixedUserInitialIndex, _fixedUserInitialPrefixIndex);
        scanInitialWords(_dynamicUserWords, _dynamicUserInitialIndex, _dynamicUserInitialPrefixIndex);
        int64_t sortStartUs = IME_PERF_NOW();
        userInitFreq.sort();
        for (auto &f : userInitFreq.items) {
            appendCandidate(f.word, 0);
            if (_all.size() >= _candidateLimit) break;
        }
        perf.userInitSortUs += IME_PERF_NOW() - sortStartUs;
        perf.userInitialUs += IME_PERF_NOW() - t;
        if (_all.size() >= _candidateLimit) { perf.exitName = "user-initial-limit"; buildPage(); return; }
    }

    // Phase 6: initial match (no vowel, consonant-only)
    if (!hasVowel && qlen >= IME_DICT_INITIAL_MIN_LEN && _dict.hasWords() &&
        !(curatedInitialFilled && qlen <= 2)) {
        int64_t t = IME_PERF_NOW();
        struct ScoredPhrase {
            int score;
            int candLen;
            std::string word;
        };
        std::vector<ScoredPhrase> initialCandidates;
        std::unordered_map<std::string, uint16_t> initialIndex;
        int initialCollectLimit = std::min<int>(IME_MAX_INITIAL_COLLECT, (int)_candidateLimit * 3);
        if (_fixedCandidatePaging) initialCollectLimit = std::min<int>(initialCollectLimit, (int)_candidateLimit);
        initialCandidates.reserve(initialCollectLimit);
        auto addInitialCandidate = [&](const std::string &word, int candLen, int score) {
            auto it = initialIndex.find(word);
            if (it != initialIndex.end()) {
                ScoredPhrase &item = initialCandidates[it->second];
                if (item.score < score) {
                    item.score = score;
                    item.candLen = candLen;
                }
                return;
            }
            if ((int)initialCandidates.size() < initialCollectLimit) {
                initialIndex.emplace(word, (uint16_t)initialCandidates.size());
                initialCandidates.push_back({score, candLen, word});
            }
        };
        int scanBudget = IME_MAX_INITIAL_GROUP_SCAN;
        if (qlen <= 2) scanBudget = std::min(IME_MAX_SHORT_INITIAL_GROUP_SCAN, 24);
        else if (qlen == 3) scanBudget = IME_MAX_MEDIUM_INITIAL_GROUP_SCAN;
        else scanBudget = IME_MAX_LONG_INITIAL_GROUP_SCAN;
        const uint8_t *wordData = _dict.wordData();
        size_t slo = 0, shi = _dict.wordDataSize();
        wordWindowCached(q, 1, slo, shi);
        size_t spos = slo;
        int safety = 0;
        while (spos < shi && safety++ < scanBudget &&
               (int)initialCandidates.size() < initialCollectLimit) {
            uint8_t cl = wordData[spos];
            if (cl == 0 || spos + 1 + cl > shi) break;
            const char *wc = (const char *)wordData + spos + 1;
            size_t next = spos + 1 + cl;
            if (next >= shi) break;
            uint8_t n = wordData[next++];
            bool initMatch = pinyinInitialStartsWithCompat(wc, cl, q, qlen);
            std::string groupInit;
            if (initMatch) groupInit = pinyinInitialCodeCompat(std::string(wc, cl));
            for (uint8_t j = 0; j < n && next < shi; j++) {
                uint8_t wl = wordData[next++];
                if (wl == 0 || next + wl + 1 > shi) {
                    next = shi;
                    break;
                }
                uint8_t wf = wordData[next + wl];
                if (initMatch) {
                    std::string w((const char *)wordData + next, wl);
                    if (wordVisible(_trad, w, wf)) {
                        int score = initialPhraseCandidateScoreFromLength((int)groupInit.length(), qlen, w);
                        // _fixedCandidatePaging only picks how the page is sliced, not
                        // how candidates rank; Phase 4c already boosts the same scores
                        // for these codes, so gate on nothing here either.
                        int ctxBoost = contextCandidateBoost(w);
                        int stableBoost = stableCandidateBoost(w);
                        score += ctxBoost + stableBoost;
                        logCandidateDebug("initial", w, score, ctxBoost, stableBoost);
                        if (score >= 0) addInitialCandidate(w, cl, score);
                    }
                }
                next += wl + 1;
            }
            spos = next;
        }
        std::stable_sort(initialCandidates.begin(), initialCandidates.end(),
            [](const ScoredPhrase &a, const ScoredPhrase &b) {
                if (a.score != b.score) return a.score > b.score;
                return a.word.length() < b.word.length();
        });
        for (auto &item : initialCandidates) {
            if (_all.size() >= _candidateLimit) break;
            if (appendCandidate(item.word, item.candLen) && item.candLen > _maxMatchLen)
                _maxMatchLen = item.candLen;
        }
        perf.initialUs += IME_PERF_NOW() - t;
    }

    // Phase 7: shorthand + tail match
    {
        int64_t t = IME_PERF_NOW();
        bool shorthandTail = false;
        std::string typedInit;
        std::string typedTail;
        if (!incompletePinyinInput && primarySplit.tokens.size() > 1 && qlen >= 3 && hasVowel) {
            int lastSylStart = qlen;
            for (int i = qlen - 1; i >= 1; i--) {
                if (strchr("aeiouv", q[i])) {
                    int j = i;
                    while (j > 0 && strchr("aeiouv", q[j-1])) j--;
                    if (j > 0 && strchr("bcdfghjklmnpqrstwxyz", q[j-1])) {
                        lastSylStart = j;
                        break;
                    }
                }
            }
            if (lastSylStart >= 2 && lastSylStart < qlen) {
                bool isPureConsonant = true;
                for (int i = 0; i < lastSylStart; i++) {
                    if (strchr("aeiouv", q[i])) { isPureConsonant = false; break; }
                }
                if (isPureConsonant) {
                    shorthandTail = true;
                    typedInit = std::string(q, lastSylStart);
                    typedTail = std::string(q + lastSylStart, qlen - lastSylStart);
                }
            }
        }
        if (shorthandTail && _dict.hasWords() && _all.size() < IME_FAST_CANDIDATE_LIMIT) {
            size_t slo = 0, shi = _dict.wordDataSize();
            wordWindowCached(typedInit.c_str(), 1, slo, shi);
            size_t spos = slo;
            int safety = 0;
            const uint8_t *wordData = _dict.wordData();
            const char *typedInitChars = typedInit.c_str();
            const char *typedTailChars = typedTail.c_str();
            int typedInitLen = (int)typedInit.length();
            int typedTailLen = (int)typedTail.length();
            while (spos < shi && _all.size() < IME_FAST_CANDIDATE_LIMIT && safety++ < IME_MAX_SHORTHAND_GROUP_SCAN) {
                uint8_t cl = wordData[spos];
                if (cl == 0 || spos + 1 + cl > shi) break;
                const char *wc = (const char *)wordData + spos + 1;
                size_t next = spos + 1 + cl;
                if (next >= shi) break;
                uint8_t n = wordData[next++];
                bool initMatch = pinyinInitialStartsWithCompat(wc, cl, typedInitChars, typedInitLen);
                int lastSylStart = cl;
                for (int i = cl - 1; i >= 0; i--) {
                    if (strchr("aeiouv", wc[i])) {
                        int j = i;
                        while (j > 0 && strchr("aeiouv", wc[j-1])) j--;
                        if (j > 0) { lastSylStart = j; break; }
                    }
                }
                const char *candTailStart = wc + lastSylStart;
                int candTailLen = cl - lastSylStart;
                bool tailMatch = false;
                if (candTailLen >= typedTailLen)
                    tailMatch = (strncmp(candTailStart, typedTailChars, typedTailLen) == 0);
                else
                    tailMatch = (strncmp(typedTailChars, candTailStart, candTailLen) == 0);
                bool groupMatch = initMatch && tailMatch;
                for (uint8_t j = 0; j < n && next < shi; j++) {
                    uint8_t wl = wordData[next++];
                    if (wl == 0 || next + wl + 1 > shi) {
                        next = shi;
                        break;
                    }
                    uint8_t wf = wordData[next + wl];
                    if (groupMatch) {
                        std::string w((const char *)wordData + next, wl);
                        if (wordVisible(_trad, w, wf) && appendCandidate(w, cl)) {
                            if (cl > _maxMatchLen) _maxMatchLen = cl;
                        }
                    }
                    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) {
                        next += wl + 1;
                        break;
                    }
                    next += wl + 1;
                }
                spos = next;
            }
        }
        perf.shorthandUs += IME_PERF_NOW() - t;
    }

    // Phase 7b: 词组前缀(组合)匹配。只追加"消费部分编码"的候选, 所以排在所有
    // 整码相位之后、Phase 8 逐字单字之前: 整串有词条(怎么会)或简码命中时仍优先,
    // 没有时用户看到的是"我们/这个/你好"而不是首音节单字。
    if (_scheme == PINYIN && hasVowel && qlen >= 3 && _dict.hasWords() &&
        _all.size() < _candidateLimit) {
        int64_t t = IME_PERF_NOW();
        int prefixLens[IME_SENTENCE_MAX_LEN + 1];
        int prefixCount = 0;
        int cum = 0;
        for (auto &tok : primarySplit.tokens) {
            cum += (int)tok.text.length();
            if (cum >= qlen) break;
            // commit 的 candContinue 只续拼消费长度 <=17 的候选; 更长的前缀一旦被选中
            // 会把剩余码一起吞掉, 所以这里不生成。
            if (cum >= 2 && cum <= 17 && prefixCount < IME_SENTENCE_MAX_LEN + 1)
                prefixLens[prefixCount++] = cum;
        }
        const uint8_t *wordData = _dict.wordData();
        // 长边界优先: "明天继续处理"先给"明天继续"(若词库有), 否则"明天"。
        for (int pi = prefixCount - 1; pi >= 0 && _all.size() < _candidateLimit; pi--) {
            int plen = prefixLens[pi];
            size_t wlo = 0, whi = _dict.wordDataSize();
            wordWindowCached(q, plen, wlo, whi);
            int ignored = 0;
            size_t wpos = _dict.wordGroupSeek(wlo, whi, q, plen, ignored);
            if (wpos >= whi) continue;
            int cl = 0;
            const uint8_t *wc = _dict.wordGroupCode(wpos, cl);
            if (!wc || cl != plen || memcmp(wc, q, (size_t)plen) != 0) continue;
            size_t next = wpos + 1 + (size_t)cl;
            if (next >= whi) continue;
            uint8_t n = wordData[next++];
            int taken = 0;
            for (uint8_t j = 0; j < n && next < whi && _all.size() < _candidateLimit; j++) {
                uint8_t wl = wordData[next];
                if (wl == 0 || next + 1 + wl + 1 > whi) break;
                std::string w((const char *)wordData + next + 1, wl);
                uint8_t wf = wordData[next + 1 + wl];
                next += 1 + (size_t)wl + 1;
                // 单字由 Phase 2/Phase 8 负责, 这里只补词组。
                if (utf8TextCharCount(w) < 2) continue;
                if (!wordVisible(_trad, w, wf)) continue;
                if (appendCandidate(w, plen) && ++taken >= IME_PARTIAL_WORD_ARCS) break;
            }
        }
        perf.prefixWordUs += IME_PERF_NOW() - t;
    }

    // Phase 8: partial (逐字) match
    _partialStart = (int)_all.size();
    _remainder.clear();
    if (qlen > 1 && _all.size() < _candidateLimit && (!incompletePinyinInput || _all.empty())) {
        int64_t t = IME_PERF_NOW();
        uint32_t zlo, zhi;
        // 逐字相位只消费首音节, 长度必须跟首选分词走。"qianguang" 的首选切分是
        // qian|guang(回溯后才成立), 但字符串本身能凑出的最长合法音节是 qiang;
        // prefixMatchLengths() 按最长优先返回 [5,4,...], 先试 qiang 就搜到 强/抢/枪
        // 并提前 break, 前/钱/千 永远排不上。先用 primarySplit 的首音节边界。
        int primaryLen = 0;
        if (!primarySplit.tokens.empty() && !primarySplit.tokens[0].partial)
            primaryLen = (int)primarySplit.tokens[0].text.length();

        // 另一种完整切分的首音节更长时(qiangou 的 qian|gou 与 qiang|ou),
        // 首选分词那组先出, 这组长边界那组随后补上, 强/抢/枪排在千/前/钱之后。
        // 只有长边界能完整切完剩余码才算(qianguang 的 qiang|uang 不合法, 不会补)。
        int altLen = 0;
        if (primaryLen >= 1 && primaryLen < qlen) {
            int scanMax = std::min(6, qlen - 1);
            for (int len = scanMax; len > primaryLen; len--) {
                if (!ime::PinyinEngine::isValidSyllable(std::string(q, len))) continue;
                if (ime::PinyinEngine::isValidCode(std::string(q + len, qlen - len))) altLen = len;
                break;  // 只认最长的那条长边界
            }
        }

        std::vector<int> tryLens;
        if (primaryLen >= 1 && primaryLen < qlen) tryLens.push_back(primaryLen);
        for (int len : ime::PinyinEngine::prefixMatchLengths(std::string(q, qlen)))
            if (std::find(tryLens.begin(), tryLens.end(), len) == tryLens.end())
                tryLens.push_back(len);
        int maxTry = qlen - 1;
        if (_maxMatchLen > 0 && _maxMatchLen < maxTry) maxTry = _maxMatchLen - 1;
        for (int len = maxTry; len >= 1; len--) {
            if (std::find(tryLens.begin(), tryLens.end(), len) == tryLens.end())
                tryLens.push_back(len);
        }
        for (int tryLen : tryLens) {
            if (tryLen >= qlen || tryLen < 1 || _all.size() >= _candidateLimit) continue;
            bool isAlt = (altLen != 0 && tryLen == altLen);
            searchWindow(q, tryLen, zlo, zhi);
            uint32_t sEnd = zhi;
            int bcount = 0;
            while (zlo < zhi && bcount++ < 200) {
                uint32_t mid = zlo + (zhi - zlo) / 2;
                char code[7]; if (!readCode(mid, code)) break;
                if (strncmp(code, q, tryLen) < 0) zlo = mid + 1;
                else zhi = mid;
            }
            int partialScanned = 0;
            for (uint32_t i = zlo; i < sEnd && _all.size() < _candidateLimit &&
                                  partialScanned++ < IME_MAX_PARTIAL_RECORD_SCAN; i++) {
                char code[7]; if (!readCode(i, code)) break;
                if (strncmp(code, q, tryLen) != 0) break;
                uint8_t f = readRecordFlag(i);
                if (f & (_trad ? 0x01 : 0x02)) continue;
                char hz[4]; if (!readHanzi(i, hz)) break;
                // 两组切分的剩余码不同, 候选取自己的消费长度(见 commit 逐字分支)。
                // 兜底边界(qia/q 这类前缀)不是完整切分, 仍按旧的共用剩余码处理。
                bool fullSplit = (tryLen == primaryLen || isAlt);
                appendCandidate(std::string(hz), (altLen != 0 && fullSplit) ? tryLen : 0);
            }
            if (_all.size() > (size_t)_partialStart) {
                if (_remainder.empty()) _remainder = _code.substr(tryLen);
            }
            if (!altLen || isAlt) break;
        }
        perf.partialUs += IME_PERF_NOW() - t;
    }

    perf.exitName = "end";
    buildPage();
}

void IME::lookupEnglishMode() {
    clearCandidates();
    _pageStart = 0;
    _curPage = 0;
    loadEnglishDict();
    std::string q = _code;
    std::string lower = q;
    for (char &c : lower) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    // 输入首字母大写时,命中的英文词条首字母跟随大写
    bool upper = !q.empty() && q[0] >= 'A' && q[0] <= 'Z';
    auto it = std::lower_bound(_englishWords.begin(), _englishWords.end(), lower);
    for (; it != _englishWords.end(); ++it) {
        if (_all.size() >= MAX_CANDIDATES) break;
        if (it->find(lower) != 0) break;
        appendCandidate(upper ? capFirst(*it) : *it, (int)q.length());
    }
    bool exact = false;
    for (auto &w : _all) if (w == q) { exact = true; break; }
    if (!exact && !_code.empty()) {
        _all.insert(_all.begin(), q);
        _candLen.insert(_candLen.begin(), (int)q.length());
        _candidateWidths.insert(_candidateWidths.begin(), -1);
        _predictCandidateKeys.insert(_predictCandidateKeys.begin(), "");
        rebuildCandidateHashes();
    }
    buildPage();
}

// v模式颜文字搜索匹配: 编码按音节表贪心切分, 查询串逐音节消费 1..音节长 个
// 字符(全拼前缀或声母缩写均可, 如 k/ka/kai/kx 都命中 kaixin)。音节表按长度
// 降序生成, 首个 strncmp 命中即最长音节。
static bool vKaomojiMatch(const char *q, size_t qlen, const char *code) {
    size_t qi = 0, ci = 0;
    while (code[ci]) {
        if (qi >= qlen) return true;
        size_t slen = 0;
        for (unsigned s = 0; s < K_KAOMOJI_SYLL_COUNT; s++) {
            size_t l = strlen(K_KAOMOJI_SYLLS[s]);
            if (strncmp(code + ci, K_KAOMOJI_SYLLS[s], l) == 0) { slen = l; break; }
        }
        if (slen == 0) slen = 1;
        size_t k = 0;
        while (k < slen && qi + k < qlen && code[ci + k] == q[qi + k]) k++;
        if (k == 0) return false;
        qi += k;
        ci += slen;
    }
    return qi >= qlen;
}

void IME::lookupKaomoji(const std::string &query) {
    if (query.empty()) return;
    for (unsigned i = 0; i < K_KAOMOJI_COUNT && _all.size() < MAX_CANDIDATES; i++) {
        const char *code = K_KAOMOJI_TABLE[i].code;
        if (code[0] == '\0' || code[0] != query[0]) continue;  // 首字符过滤+跳过常用块
        if (!vKaomojiMatch(query.data(), query.size(), code)) continue;
        const char *face = K_KAOMOJI_TABLE[i].face;
        appendCandidate(face, (int)_code.length());
    }
}

static int currentVModeKind() {
    std::string k = g_settings.imeVMode();
    if (k == "number") return IME::V_NUMBER;
    if (k == "punct") return IME::V_PUNCT;
    return IME::V_KAOMOJI;
}

void IME::lookupVMode() {
    clearCandidates();
    _pageStart = 0;
    _curPage = 0;
    _sel = 0;
    std::string body = _code.length() > 1 ? _code.substr(1) : "";
    if (body.empty()) {
        if (_vModeKind == V_PUNCT) {
            // 裸 v 标点模式: 等同 v/bd, 出中文标点候选
            lookupKaomoji("bd");
            buildPage();
            return;
        }
        if (_vModeKind == V_NUMBER) {
            // 裸 v 数字模式: 依次列出 0-9 阿拉伯数字、1-10 罗马数字, 固定顺序
            // 不按词频调整, 方便 40% 配列没有数字键时从候选区选数字。
            for (int i = 0; i <= 9; i++) {
                appendCandidate(std::to_string(i), 1);
            }
            for (int i = 1; i <= 10; i++) {
                appendCandidate(romanNumber(i), 1);
            }
            buildPage();
            return;
        }
        // 裸 v 颜文字模式: 常用文字表情(原中文标点候选改由 v/bd/ 搜索)
        for (unsigned i = 0; i < K_KAOMOJI_HOT && i < K_KAOMOJI_COUNT; i++) {
            appendCandidate(K_KAOMOJI_TABLE[i].face, 1);
        }
        buildPage();
        return;
    }

    // 闭合命令(v/t/ v/d/ v/w/,以 / 结尾):出候选,数字键/方向键选择。
    // 未闭合(v/t)不出候选,避免选词歧义。
    if (body == "/t/" || body == "/d/" || body == "/w/") {
        for (auto &s : vTimeDateWeek(body.substr(0, body.size() - 1))) {
            appendCandidate(s, (int)_code.length());
        }
        buildPage();
        return;
    }

    if (body[0] == '/') {
        std::string num = body.substr(1);
        if (num.empty()) {
            // v/ 默认显示常用颜文字, 继续输入编码再过滤
            for (unsigned i = 0; i < K_KAOMOJI_HOT && i < K_KAOMOJI_COUNT; i++) {
                appendCandidate(K_KAOMOJI_TABLE[i].face, (int)_code.length());
            }
            buildPage();
            return;
        }
        bool allDigits = !num.empty();
        for (char c : num) if (c < '0' || c > '9') { allDigits = false; break; }
        if (allDigits) {
            uint64_t n = 0;
            for (char c : num) n = n * 10 + (uint64_t)(c - '0');
            appendCandidate(chineseDigits(n, false), (int)_code.length());
            appendCandidate(chineseDigits(n, true), (int)_code.length());
            if (n >= 1 && n <= 99) {
                appendCandidate(romanNumber((int)n), (int)_code.length());
            }
        } else {
            // v/编码(闭合 v/编码/ 可数字键直选): 按拼音/声母前缀搜文字表情与标点。
            // 纯字母才进搜索; 数字/混合编码无候选。
            std::string q = num;
            if (!q.empty() && q.back() == '/') q.pop_back();
            bool allAlpha = !q.empty();
            for (char c : q) {
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) { allAlpha = false; break; }
            }
            if (allAlpha) {
                std::string lq = q;
                for (char &c : lq) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                lookupKaomoji(lq);
            }
        }
        buildPage();
        return;
    }

    if (_vModeKind == V_NUMBER) {
        bool allDigits = !body.empty();
        for (char c : body) if (c < '0' || c > '9') { allDigits = false; break; }
        if (allDigits) {
            uint64_t n = 0;
            for (char c : body) n = n * 10 + (uint64_t)(c - '0');
            appendCandidate(chineseDigits(n, false), (int)_code.length());
            appendCandidate(chineseDigits(n, true), (int)_code.length());
            if (n >= 1 && n <= 99) appendCandidate(romanNumber((int)n), (int)_code.length());
            buildPage();
            return;
        }
    }

    int y = 0, m = 0, d = 0;
    bool isDate = parseDateParts(body, y, m, d);
    if (isDate) {
        char arabic[32];
        snprintf(arabic, sizeof(arabic), "%d年%d月%d日", y, m, d);
        appendCandidate(arabic, (int)_code.length());
        std::string cn = chineseYear(y) + "年" + chineseDayMonth(m) + "月" + chineseDayMonth(d) + "日";
        appendCandidate(cn, (int)_code.length());
    }

    bool allAlpha = true;
    for (char c : body) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) { allAlpha = false; break; }
    }
    if (allAlpha) {
        loadEnglishDict();
        std::string lower = body;
        for (char &c : lower) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        // 输入首字母大写时,命中的英文词条首字母跟随大写
        bool upper = body[0] >= 'A' && body[0] <= 'Z';
        auto it = std::lower_bound(_englishWords.begin(), _englishWords.end(), lower);
        for (; it != _englishWords.end(); ++it) {
            if (_all.size() >= MAX_CANDIDATES) break;
            if (it->find(lower) != 0) break;
            std::string w = upper ? capFirst(*it) : *it;
            appendCandidate(w, (int)_code.length());
        }
        bool dup = false;
        for (auto &e : _all) if (e == body) { dup = true; break; }
        if (!dup) {
            _all.insert(_all.begin(), body);
            _candLen.insert(_candLen.begin(), (int)_code.length());
            _candidateWidths.insert(_candidateWidths.begin(), -1);
            _predictCandidateKeys.insert(_predictCandidateKeys.begin(), "");
            rebuildCandidateHashes();
        }
    }

    buildPage();
}

// 单引号分词查词: 编码形如 "xi'an" / "an'guang", 按 ' 切成音节段。
// 1) 用户词典整码/去分隔整码匹配; 2) 补充词典表(seg_table.h) 分段前缀匹配;
// 3) 主词典词组: 拼接码精确匹配且字数=段数;
// 4) 逐字匹配: 首段单字候选, 选中后按 seg0Next 消费跳下一段续拼(见 commit 的 candContinue)。
// 全部视为整码消费。
void IME::lookupSegmented() {
    std::vector<std::string> segs;
    ime::PinyinSplit split = ime::PinyinEngine::primarySplit(_code, true);
    for (auto &token : split.tokens) segs.push_back(token.text);
    if (segs.empty()) segs = splitSyllableText(_code.c_str());
    if (segs.empty()) return;
    std::string q;
    for (auto &s : segs) q += s;
    std::vector<std::string> aliasCodes = alternateInputCodes(q, _fuzzyConfigCache);
    int fullLen = (int)_code.length();
    rebuildUserWordIndexes();

    // 1) 用户词典: 显式分词和去分隔编码共享学习结果
    RankedList userMatches;
    auto scanSegmentedUserWords = [&](const std::vector<UserEntry> &entries,
                                      const UserCodeIndex &index,
                                      const UserPrefixIndex &prefixIndex) {
    std::vector<uint16_t> indices;
    addUserPrefixIndexMatches(indices, index, q.c_str(), (int)q.length());
    addUserPrefixIndexMatches(indices, prefixIndex, q.c_str(), (int)q.length());
    for (auto &aliasCode : aliasCodes)
    {
        addUserPrefixIndexMatches(indices, index, aliasCode.c_str(), (int)aliasCode.length());
        addUserPrefixIndexMatches(indices, prefixIndex, aliasCode.c_str(), (int)aliasCode.length());
    }
    for (uint16_t entryIdx : indices) {
        if (entryIdx >= entries.size()) continue;
        auto &p = entries[entryIdx];
        if (p.trad != _trad) continue;
        if (p.word.length() <= 3) continue;
        std::string matchedCode;
        bool matched = userCodeMatchesPrefix(p.code, q.c_str(), (int)q.length(), &matchedCode);
        for (auto &aliasCode : aliasCodes) {
            if (matched) break;
            matched = userCodeMatchesPrefix(p.code, aliasCode.c_str(), (int)aliasCode.length(), &matchedCode);
        }
        if (!matched) continue;
        int score = userCandidateScore(matchedCode, p.count, (int)q.length());
        userMatches.add(p.word, 0, score, 0);
    }
    };
    scanSegmentedUserWords(_fixedUserWords, _fixedUserCodeIndex, _fixedUserCodePrefixIndex);
    scanSegmentedUserWords(_dynamicUserWords, _dynamicUserCodeIndex, _dynamicUserCodePrefixIndex);
    userMatches.sort();
    for (auto &m : userMatches.items) {
        appendCandidate(m.word, fullLen);
        if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
    }

    // 2) 补充词典表
    std::vector<ime::PinyinSplit> aliasSplits;
    for (auto &aliasCode : aliasCodes) {
        std::vector<ime::PinyinSplit> moreSplits = ime::PinyinEngine::splitVariants(aliasCode, true, 4);
        aliasSplits.insert(aliasSplits.end(), moreSplits.begin(), moreSplits.end());
    }
    std::vector<uint16_t> segIndices;
    addSegPrefixCandidates(segIndices, SEG_CODE_ORDER, SEG_CODE_INDEX, q.c_str(), (int)q.length());
    for (auto &aliasCode : aliasCodes) {
        addSegPrefixCandidates(segIndices, SEG_CODE_ORDER, SEG_CODE_INDEX,
                               aliasCode.c_str(), (int)aliasCode.length());
    }
    std::stable_sort(segIndices.begin(), segIndices.end());
    for (uint16_t segIdx : segIndices) {
        if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
        int i = segIdx;
        if (segs.size() > SEG_TABLE[i].syllableCount) continue;
        bool ok = syllableTextStartsWithSegments(SEG_TABLE[i].syllables, segs);
        if (ok) {
            ok = strncmp(q.c_str(), SEG_TABLE[i].code, q.length()) == 0;
        }
        if (!ok && !aliasSplits.empty()) {
            for (auto &split : aliasSplits) {
                int typedCodeLen = pinyinJoinedLength(split.tokens);
                int entryCodeLen = (int)strlen(SEG_TABLE[i].code);
                if (typedCodeLen > entryCodeLen) continue;
                if (!pinyinTokensMatchCodePrefix(split.tokens, SEG_TABLE[i].code, entryCodeLen)) continue;
                if (pinyinSegmentsMatchText(split.tokens, SEG_TABLE[i].syllables)) { ok = true; break; }
            }
        }
        if (!ok) continue;
        appendCandidate(SEG_TABLE[i].word, fullLen);
    }

    // 3) 主词典词组: 拼接码精确匹配 + 字数/3 == 段数
    if (_dict.hasWords() && q.length() >= 2 && _all.size() < IME_FAST_CANDIDATE_LIMIT) {
        const uint8_t *wordData = _dict.wordData();
        int wordTextLen = (int)segs.size() * 3;
        auto scanExactPhrase = [&](const std::string &scanCode) {
            if (scanCode.length() < 2) return;
            size_t wlo = 0, whi = _dict.wordDataSize();
            wordWindowCached(scanCode.c_str(), (int)scanCode.length(), wlo, whi);
            int scanLen = (int)scanCode.length();
            // 精确匹配最多只可能命中一组: seek 到首个 >= scanCode 的组, 不相等就说明不存在。
            int ignored = 0;
            size_t wpos = _dict.wordGroupSeek(wlo, whi, scanCode.c_str(), scanLen, ignored);
            if (wpos >= whi) return;
            uint8_t cl = wordData[wpos];
            const char *wc = (const char *)wordData + wpos + 1;
            size_t next = wpos + 1 + cl;
            if (cl == 0 || wpos + 1 + cl > whi || next >= whi ||
                (int)cl != scanLen || memcmp(wc, scanCode.c_str(), (size_t)scanLen) != 0) {
                return;
            }
            uint8_t n = wordData[next++];
            for (uint8_t j = 0; j < n && next < whi; j++) {
                uint8_t wl = wordData[next++];
                if (wl == 0 || next + wl + 1 > whi) break;
                uint8_t wf = wordData[next + wl];
                if ((int)wl == wordTextLen) {
                    std::string w((const char *)wordData + next, wl);
                    if (wordVisible(_trad, w, wf)) appendCandidate(w, fullLen);
                    if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
                }
                next += wl + 1;
            }
        };
        scanExactPhrase(q);
        for (auto &aliasCode : aliasCodes) {
            if (_all.size() >= IME_FAST_CANDIDATE_LIMIT) break;
            scanExactPhrase(aliasCode);
        }
    }

    // 4) 逐字匹配: 首段单字前缀候选(词组之后)。选中后消费 seg0Next 字节跳到
    //    下一段续拼(如 xi'an 选"西"后余下 "an" 查字), 由 commit 的 candContinue 推进。
    if (_all.size() < IME_FAST_CANDIDATE_LIMIT) {
        int seg0Next = (segs.size() > 1) ? ((int)segs[0].length() + 1) : fullLen;
        appendSingleCharCandidates(segs[0], seg0Next);
    }

    _partialStart = (int)_all.size();
}

// 主词典单字前缀匹配: 与 lookup() Phase 2 相同扫描, 但消费长度由调用方指定
// (分词逐字续拼时是跳到下一段的字节偏移, 而非词典码长)。
void IME::appendScoredSingleChars(const char *prefix, int qlen, int scanBudget,
                                  bool codeLenFromRecord, int fixedCandLen, size_t cap) {
    if (!prefix || qlen < 1) return;
    if (cap == 0) cap = _candidateLimit;
    if (_all.size() >= cap) return;
    uint32_t lo, hi;
    searchWindow(prefix, qlen, lo, hi);
    uint32_t scanEnd = hi;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        char code[7];
        if (!readCode(mid, code)) break;
        if (strncmp(code, prefix, qlen) < 0) lo = mid + 1;
        else hi = mid;
    }
    _singleScratch.clear();
    int scanned = 0;
    // Scoring is deferred to a sort after the scan, so _all does not grow here and
    // the scan is bounded by scanBudget alone. Duplicates of rows already in _all
    // are dropped later by appendCandidate, so a low-scoring dupe never shadows a
    // higher-scoring row that has not been scanned yet.
    for (uint32_t i = lo; i < scanEnd && scanned++ < scanBudget; i++) {
        char code[7];
        if (!readCode(i, code)) break;
        if (strncmp(code, prefix, qlen) != 0) break;
        uint8_t f = readRecordFlag(i);
        if (f & (_trad ? 0x01 : 0x02)) continue;
        char hz[4];
        if (!readHanzi(i, hz)) break;
        std::string word(hz);
        int score = -(int)_singleScratch.size() * IME_SINGLE_PRIOR_STEP;
        int ctxBoost = contextCandidateBoost(word);
        if (ctxBoost > IME_SINGLE_CTX_BOOST_CAP) ctxBoost = IME_SINGLE_CTX_BOOST_CAP;
        int stableBoost = stableCandidateBoost(word);
        score += ctxBoost + stableBoost;
        logCandidateDebug("single", word, score, ctxBoost, stableBoost);
        _singleScratch.push_back({word, codeLenFromRecord ? (int)strlen(code) : fixedCandLen, score});
    }
    if (_singleScratch.size() > 1) {
        std::stable_sort(_singleScratch.begin(), _singleScratch.end(),
            [](const SingleScratchEntry &a, const SingleScratchEntry &b) {
                return a.score > b.score;
        });
    }
    for (auto &e : _singleScratch) {
        if (_all.size() >= cap) break;
        if (appendCandidate(e.word, e.codeLen) && codeLenFromRecord &&
            e.codeLen > _maxMatchLen)
            _maxMatchLen = e.codeLen;
    }
}

void IME::appendSingleCharCandidates(const std::string &prefix, int candLen, size_t cap) {
    int qlen = (int)prefix.length();
    if (cap == 0) cap = _candidateLimit;
    int scanBudget = (candLen > 0 && candLen <= 2) ?
        IME_MAX_SHORT_CONSONANT_SINGLE_SCAN : IME_MAX_SINGLE_RECORD_SCAN;
    appendScoredSingleChars(prefix.c_str(), qlen, scanBudget,
                            /*codeLenFromRecord=*/false, candLen, cap);
}

// ── 整句覆盖(#12) ────────────────────────────────────────────────────────────
// 长全拼串在词表里没有整串条目, 前面的相位只会给出首音节的单字(Phase 8 逐字匹配),
// 所以这个相位排在 lookup 最前面, 整句候选取代那些单字坐上首屏。
// 这里把编码切成一张词图, 用 beam search 找覆盖整串的若干条最优路径:
//   词弧   词典词组, 其码恰好等于 [pos, pos+cl) 这一段
//   单字弧 该段恰好是一个合法音节, 取单字表里最高频的几个字
// 弧 = (lo, hi, word, score), 用 word 消费掉编码的 [lo, hi) 段。
// 词弧按字数给正分, 单字弧给负分, 每条弧统一扣一个罚项: 少了罚项, DP 一定会把
// "xian" 拆成 "xi"+"an" 去多赚一条弧的分。位次按桶内顺序当词频先验。
void IME::collectSentenceArcs(int pos, const char *code, int len) {
    const int remain = len - pos;
    if (remain <= 0) return;
    const int totalLeft = IME_SENTENCE_TOTAL_SCAN - _sentenceGroupsScanned;
    if (totalLeft <= 0) return;
    const int budget = totalLeft < IME_SENTENCE_BUCKET_SCAN ? totalLeft : IME_SENTENCE_BUCKET_SCAN;
    // 搭配分只给整句首词: 上一次上屏预测的是下一句的起头, 句中词与它没有搭配关系。
    auto ctxBoost = [&](const std::string &w) {
        if (pos != 0) return 0;
        int cb = contextCandidateBoost(w);
        return cb > IME_SENTENCE_CTX_CAP ? IME_SENTENCE_CTX_CAP : cb;
    };
    auto pushWordArc = [&](const std::string &w, int cl, int rank) {
        SentenceArc arc;
        arc.lo = (uint8_t)pos;
        arc.hi = (uint8_t)(pos + cl);
        arc.score = IME_SENTENCE_WORD_UNIT * (utf8TextCharCount(w) - 1)
                  - IME_SENTENCE_RANK_WORD * rank - IME_SENTENCE_ARC_PENALTY
                  + IME_SENTENCE_LEN_BIAS * cl * (len - pos)
                  + ctxBoost(w);
        arc.word = w;
        _sentenceArcs.push_back(std::move(arc));
    };

    // 1) 词典词弧。词表只按前两位分桶, 桶内组记录变长且没有长度字段; 从桶首顺扫时, 要找的
    //    匹配前缀之间还夹着大量不匹配的组(实测 pos 0 就要跨 2314 组, 占整个整句相位七成),
    //    检查点索引也救不了——它只省掉"桶首→首个匹配前缀"这一小段。这里改成对每个前缀长度
    //    各 seek 一次: 命中就取该组的词弧, 再探更长前缀; 一旦"第一个 ≥ 该前缀的组在前 L 字节
    //    内就分歧", 更长的前缀必然也不匹配(否则它会是第一个 ≥ 该前缀的组), 直接停。词弧的
    //    顺序、rank 与顺扫逐条一致, 且完全不扫不匹配的组。
    if (_dict.hasWords()) {
#if PJOURNAL_IME_PERF_LOG
        int64_t tWord = IME_PERF_NOW();
#endif
        size_t wlo = 0, whi = 0;
        wordWindowCached(code + pos, remain >= 2 ? 2 : 1, wlo, whi);
        const uint8_t *wordData = _dict.wordData();
        int scanned = 0;
        if (wlo < whi) {
            for (int L = IME_SENTENCE_MIN_WORD_CODE_LEN; L <= remain && scanned < budget; L++) {
#if PJOURNAL_IME_PERF_LOG
                g_sentencePerf.seekCalls++;
#endif
                const size_t off = _dict.wordGroupSeek(wlo, whi, code + pos, L, scanned);
                if (off >= whi) break;  // 桶里没有 ≥ 该前缀的组, 更长前缀也不会有
                int cl = 0;
                const uint8_t *wc = _dict.wordGroupCode(off, cl);
                if (!wc) break;
                if (cl == L && memcmp(wc, code + pos, (size_t)L) == 0) {
                    size_t p = off + 1 + cl;
                    if (p < whi) {
                        uint8_t n = wordData[p++];
                        int taken = 0;
                        for (uint8_t j = 0; j < n; j++) {
                            if (p + 1 > whi) break;
                            uint8_t wl = wordData[p];
                            if (wl == 0 || p + 1 + wl + 1 > whi) break;
                            if (taken < IME_SENTENCE_WORD_ARCS) {
                                std::string w((const char *)wordData + p + 1, wl);
                                if (wordVisible(_trad, w, wordData[p + 1 + wl])) {
                                    pushWordArc(w, cl, taken);
                                    taken++;
                                }
                            }
                            p += 1 + wl + 1;
                        }
                    }
                    continue;  // 命中, 继续探更长前缀
                }
                if (cl <= L || memcmp(wc, code + pos, (size_t)L) != 0) break;
                // 否则 wc 比该前缀长且以它开头, 继续探更长前缀
            }
        }
        _sentenceGroupsScanned += scanned;
#if PJOURNAL_IME_PERF_LOG
        g_sentencePerf.wordArcUs += IME_PERF_NOW() - tWord;
#endif
    }

    // 2) 单字弧: 段必须恰好是一个合法音节, 否则 "xian" 会被当两个段各出一个字。
#if PJOURNAL_IME_PERF_LOG
    int64_t tSingle = IME_PERF_NOW();
#endif
    const int maxSyl = remain < MAX_CODE_LEN ? remain : MAX_CODE_LEN;
    for (int cl = 1; cl <= maxSyl; cl++) {
        char syl[MAX_CODE_LEN + 1];
        memcpy(syl, code + pos, cl);
        syl[cl] = '\0';
        if (!ime::PinyinEngine::isValidSyllable(syl)) continue;
#if PJOURNAL_IME_PERF_LOG
        g_sentencePerf.sylProbes++;
#endif
        uint32_t slo = 0, shi = 0;
        searchWindow(code + pos, cl, slo, shi);
        uint32_t i = _dict.lowerBoundSingle(code + pos, cl, slo, shi);
        int taken = 0;
        for (; i < shi && taken < IME_SENTENCE_SINGLE_ARCS; i++) {
#if PJOURNAL_IME_PERF_LOG
            g_sentencePerf.singleRecords++;
#endif
            char rcode[MAX_CODE_LEN + 1];
            if (!readCode(i, rcode)) break;
            if (strncmp(rcode, code + pos, cl) != 0) break;
            if (readRecordFlag(i) & (_trad ? 0x01 : 0x02)) continue;
            char hz[HANZI_SIZE + 1];
            if (!readHanzi(i, hz)) break;
            SentenceArc arc;
            arc.lo = (uint8_t)pos;
            arc.hi = (uint8_t)(pos + cl);
            arc.word = hz;
            arc.score = IME_SENTENCE_SINGLE - IME_SENTENCE_RANK_SINGLE * taken
                      + IME_SENTENCE_LEN_BIAS * cl * (len - pos) + ctxBoost(arc.word);
            _sentenceArcs.push_back(std::move(arc));
            taken++;
        }
    }
#if PJOURNAL_IME_PERF_LOG
    g_sentencePerf.singleArcUs += IME_PERF_NOW() - tSingle;
    int64_t tUser = IME_PERF_NOW();
#endif

    // 3) 用户词库词弧。桶按前两位分且桶很小, 直接扫桶比走词典便宜; 桶内已按使用
    //    次数降序, 所以位次就是频率先验。
    auto scanUserArcs = [&](const std::vector<UserEntry> &entries,
                            const UserCodeIndex &index) {
        auto it = index.find(segPrefixKey(code + pos, remain >= 2 ? 2 : 1));
        if (it == index.end()) return;
#if PJOURNAL_IME_PERF_LOG
        g_sentencePerf.userBucketHits++;
#endif
        int taken = 0;
        for (uint16_t ei : it->second) {
            if (taken >= IME_SENTENCE_WORD_ARCS) break;
            if (ei >= entries.size()) continue;
            const UserEntry &e = entries[ei];
            if (e.trad != _trad) continue;
            std::string ec = e.code;
            if (ec.find('\'') != std::string::npos) ec = ime::PinyinEngine::removeSplit(ec);
            int cl = (int)ec.length();
            if (cl < 2 || cl > remain) continue;
            if (memcmp(ec.c_str(), code + pos, cl) != 0) continue;
            pushWordArc(e.word, cl, taken);
            taken++;
        }
    };
    scanUserArcs(_fixedUserWords, _fixedUserCodeIndex);
    scanUserArcs(_dynamicUserWords, _dynamicUserCodeIndex);
#if PJOURNAL_IME_PERF_LOG
    g_sentencePerf.userArcUs += IME_PERF_NOW() - tUser;
#endif
}

void IME::appendSentenceCandidates(const char *code, int len) {
    if (!code || len < IME_SENTENCE_MIN_LEN || len > IME_SENTENCE_MAX_LEN) return;
#if PJOURNAL_IME_PERF_LOG
    g_sentencePerf = SentencePerfSub();
#endif
    _sentenceArcs.clear();
    _sentenceNodes.clear();
    _sentenceCands.clear();
    _sentenceByHi.clear();
    _sentenceNodeOff.assign(len + 2, 0);
    _sentenceByHiOff.assign(len + 2, 0);
    _sentenceGroupsScanned = 0;

    // 词典词码仍由拼音音节拼成, 所以只有音节边界才可能成为整句路径起点。
    // 先用单字音节做一个轻量 reachability 剪枝, 避免在 "womenxianza" 的 o/m/e/x/i...
    // 这类音节内部位置反复 seek 词典组。单字弧仍在 collectSentenceArcs 里生成, 这里
    // 只是跳过不可到达的起点, 不改变可行路径的打分或排序。
    bool reachable[IME_SENTENCE_MAX_LEN + 1] = {};
    reachable[0] = true;
    for (int pos = 0; pos < len; pos++) {
        if (!reachable[pos]) continue;
        const int remain = len - pos;
        const int maxSyl = remain < MAX_CODE_LEN ? remain : MAX_CODE_LEN;
        for (int cl = 1; cl <= maxSyl; cl++) {
            char syl[MAX_CODE_LEN + 1];
            memcpy(syl, code + pos, cl);
            syl[cl] = '\0';
            if (ime::PinyinEngine::isValidSyllable(syl))
                reachable[pos + cl] = true;
        }
    }

    for (int pos = 0; pos < len; pos++) {
        if (reachable[pos]) collectSentenceArcs(pos, code, len);
    }
    if (_sentenceArcs.empty()) return;

    // 弧按终点分桶(计数排序), DP 就能按 hi 升序一次成型: 走到 hi 时所有 lo < hi
    // 的 beam 都已经定型, 不必再维护每位置的待选表。
#if PJOURNAL_IME_PERF_LOG
    int64_t tDp = IME_PERF_NOW();
#endif
    int hiCount[IME_SENTENCE_MAX_LEN + 2] = {};
    for (const SentenceArc &arc : _sentenceArcs) {
        if (arc.hi >= 1 && arc.hi <= len) hiCount[arc.hi]++;
    }
    int acc = 0;
    for (int h = 1; h <= len; h++) {
        _sentenceByHiOff[h] = acc;
        acc += hiCount[h];
    }
    _sentenceByHiOff[len + 1] = acc;
    _sentenceByHi.assign(acc, 0);
    int cursor[IME_SENTENCE_MAX_LEN + 2];
    for (int h = 1; h <= len + 1; h++) cursor[h] = _sentenceByHiOff[h];
    for (int ai = 0; ai < (int)_sentenceArcs.size(); ai++) {
        int h = _sentenceArcs[ai].hi;
        if (h >= 1 && h <= len) _sentenceByHi[cursor[h]++] = (int16_t)ai;
    }

    _sentenceNodes.push_back({-1, -1, 0});  // 位置 0 的根
    _sentenceNodeOff[0] = 0;
    auto byScoreDesc = [](const SentenceCand &a, const SentenceCand &b) {
        return a.score > b.score;
    };
    for (int hi = 1; hi <= len; hi++) {
        _sentenceNodeOff[hi] = (int)_sentenceNodes.size();
        _sentenceCands.clear();
        for (int k = _sentenceByHiOff[hi]; k < _sentenceByHiOff[hi + 1]; k++) {
            const SentenceArc &arc = _sentenceArcs[_sentenceByHi[k]];
            int nStart = _sentenceNodeOff[arc.lo];
            int nEnd = _sentenceNodeOff[arc.lo + 1];
            for (int ni = nStart; ni < nEnd; ni++)
                _sentenceCands.push_back({(int16_t)ni, _sentenceByHi[k],
                                          _sentenceNodes[ni].score + arc.score});
        }
        if ((int)_sentenceCands.size() > IME_SENTENCE_BEAM) {
            std::partial_sort(_sentenceCands.begin(),
                              _sentenceCands.begin() + IME_SENTENCE_BEAM,
                              _sentenceCands.end(), byScoreDesc);
            _sentenceCands.resize(IME_SENTENCE_BEAM);
        } else {
            std::sort(_sentenceCands.begin(), _sentenceCands.end(), byScoreDesc);
        }
        for (const SentenceCand &c : _sentenceCands)
            _sentenceNodes.push_back({c.parent, c.arc, c.score});
        _sentenceNodeOff[hi + 1] = (int)_sentenceNodes.size();
    }
#if PJOURNAL_IME_PERF_LOG
    g_sentencePerf.dpUs = IME_PERF_NOW() - tDp;
    int64_t tEmit = IME_PERF_NOW();
#endif

    // 位置 len 的节点已按分降序, 顺序回溯父链拼文本。重复(不同切分拼出同一句)
    // 交给 hasCandidate 过滤, 所以多留几个节点凑够 IME_SENTENCE_RESULTS 条。
    std::string text;
    int emitted = 0;
    for (int ni = _sentenceNodeOff[len];
         ni < _sentenceNodeOff[len + 1] && emitted < IME_SENTENCE_RESULTS; ni++) {
        text.clear();
        for (int cur = ni; cur > 0;) {
            const SentenceNode &nd = _sentenceNodes[cur];
            if (nd.arc < 0) break;
            text.insert(0, _sentenceArcs[nd.arc].word);
            cur = nd.parent;
        }
        if (text.empty() || hasCandidate(text, candidateHash(text))) continue;
        if (appendCandidate(text, len)) emitted++;
        if (_all.size() >= _candidateLimit) break;
    }
#if PJOURNAL_IME_PERF_LOG
    g_sentencePerf.emitUs = IME_PERF_NOW() - tEmit;
#endif
}

void IME::beginPredict(const std::string &text, bool afterSpaceCommit) {
    reset();
    std::string mode = g_settings.imePredictMode();
    if (mode == "off") return;
    if (mode == "space" && !afterSpaceCommit) return;
    if (text.empty()) return;
    ensureUserDictLoaded();
    rebuildUserPredictIndex();
    std::vector<std::string> keys;
    addContextTailKeys(keys, text);
    if (keys.empty()) return;

    std::vector<RankedPredictCandidate> ranked;
    int order = 0;
    for (auto &keyText : keys) {
        int keyChars = utf8TextCharCount(keyText);
        auto indexIt = _userPredictIndex.find(keyText);
        if (indexIt != _userPredictIndex.end()) {
            for (uint16_t entryIdx : indexIt->second) {
                if (entryIdx >= _userPredictWords.size()) continue;
                auto &p = _userPredictWords[entryIdx];
                if (p.trad != _trad) continue;
                if (rejectedPredictWord(keyText, p.word)) continue;
                int wordChars = utf8TextCharCount(p.word);
                int score = p.count * 24 + keyChars * 1500 - std::max(0, wordChars - 2) * 40;
                addRankedPredictCandidate(ranked, keyText, p.word, score, 300, order++);
            }
        }
        if (_dict.hasPredictions()) {
            ime::Im3Dictionary::PredictGroup group;
            if (_dict.findPredictGroup(keyText, group))
                for (auto &word : group.candidates) {
                    if (rejectedPredictWord(keyText, word)) continue;
                    int wordChars = utf8TextCharCount(word);
                    int score = keyChars * 1500 + 800 - std::max(0, wordChars - 2) * 50;
                    addRankedPredictCandidate(ranked, keyText, word, score, 200, order++);
                }
        }
        for (auto &entry : BUILTIN_PREDICT) {
            if (keyText == entry.key) {
                for (int i = 0; entry.candidates[i]; i++) {
                    std::string word = entry.candidates[i];
                    if (rejectedPredictWord(keyText, word)) continue;
                    int wordChars = utf8TextCharCount(word);
                    int score = keyChars * 1500 + 500 - i * 8 - std::max(0, wordChars - 2) * 60;
                    addRankedPredictCandidate(ranked, keyText, word, score, 100, order++);
                }
                break;
            }
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
        [](const RankedPredictCandidate &a, const RankedPredictCandidate &b) {
            if (a.score != b.score) return a.score > b.score;
            if (a.sourceRank != b.sourceRank) return a.sourceRank > b.sourceRank;
            return a.order < b.order;
        });
    for (auto &item : ranked) {
        size_t before = _all.size();
        if (appendCandidate(item.word, 0) && _all.size() > before)
            _predictCandidateKeys.back() = item.key;
    }
    if (_all.empty()) {
        _predChar.clear();
        reset();
        return;
    }
    _predChar = !_predictCandidateKeys.empty() && !_predictCandidateKeys[0].empty()
        ? _predictCandidateKeys[0] : keys[0];
    _predicting = true;
    buildPage();
}

void IME::buildPage() {
    int64_t pageStartUs = IME_PERF_NOW();
    _page.clear();
    _sel = 0;  // 换页/重新查词后高亮回到首个候选
    if (_all.empty()) {
        _pageStart = 0;
        _curPage = 0;
        _pageStarts.clear();
        _pageAnchor = -1;
        return;
    }
    if (!_fixedCandidatePaging && _widthFn && _displayWidth > 0) {
        // 按显示宽度分页: 与各界面候选行渲染一致, " 编号." 前缀 + 候选文本,
        // 一行放不下则把该候选归入下一页, 保证候选不被隐藏。
        // 功能键上屏开启时, 前缀换成对应的功能键符号, 且每页最多 FUNC_COMMIT_SLOTS 项。
        int anchor = _pageAnchor;
        _pageStarts.clear();
        _pageStarts.push_back(0);
        int lineW = 0;
        const bool funcCommit = funcCommitEnabled();
        const int maxSlots = funcCommit ? FUNC_COMMIT_SLOTS : 9;
        int numWidths[10] = {};
        std::string slotPrefixes[10];
        for (int s = 0; s < maxSlots; s++) {
            if (funcCommit) {
                slotPrefixes[s] = " " + funcCommitSymbol(s) + ".";
            } else {
                char num[16];
                snprintf(num, sizeof(num), " %d.", s + 1);
                slotPrefixes[s] = num;
            }
            numWidths[s] = _widthFn(slotPrefixes[s].c_str());
        }
        for (int i = 0; i < (int)_all.size(); i++) {
            int pageCount = i - (int)_pageStarts.back();
            if (i >= (int)_candidateWidths.size()) _candidateWidths.resize(_all.size(), -1);
            if (_candidateWidths[i] < 0) _candidateWidths[i] = _widthFn(_all[i].c_str());
            const int prefixSlot = pageCount < maxSlots ? pageCount : maxSlots - 1;
            int partW = numWidths[prefixSlot] + _candidateWidths[i];
            if (lineW > 0 && (pageCount >= maxSlots || lineW + partW > _displayWidth)) {
                _pageStarts.push_back(i);
                lineW = 0;
                partW = numWidths[0] + _candidateWidths[i];
            }
            lineW += partW;
            if (anchor < 0 && (int)_pageStarts.size() > _curPage + 1) break;
            if (anchor >= 0 && (int)_pageStarts.size() > _curPage + 1 &&
                _pageStarts.back() > anchor) {
                break;
            }
        }
        if (_pageAnchor >= 0) {
            for (int i = 0; i < (int)_pageStarts.size(); i++) {
                int end = (i + 1 < (int)_pageStarts.size()) ? _pageStarts[i + 1] : (int)_all.size();
                if (_pageAnchor >= _pageStarts[i] && _pageAnchor < end) {
                    _curPage = i;
                    break;
                }
            }
            _pageAnchor = -1;
        }
        if (_curPage < 0) _curPage = 0;
        if (_curPage >= (int)_pageStarts.size()) _curPage = (int)_pageStarts.size() - 1;
        _pageStart = _pageStarts[_curPage];
        int end = (_curPage + 1 < (int)_pageStarts.size()) ? _pageStarts[_curPage + 1] : (int)_all.size();
        for (int i = _pageStart; i < end; i++) _page.push_back(_all[i]);
    } else {
        // 退化: 未注册宽度回调时按固定每页数量分页
        const int ps = effectivePageSize();
        _pageStarts.clear();
        for (int i = 0; i < (int)_all.size(); i += ps) _pageStarts.push_back(i);
        if (_pageAnchor >= 0) {
            _curPage = _pageAnchor / ps;
            _pageAnchor = -1;
        }
        if (_curPage < 0) _curPage = 0;
        if (_curPage >= (int)_pageStarts.size()) _curPage = (int)_pageStarts.size() - 1;
        _pageStart = _pageStarts[_curPage];
        for (int i = _pageStart; i < (int)_all.size() && (int)_page.size() < ps; i++)
            _page.push_back(_all[i]);
    }
    int64_t pageUs = IME_PERF_NOW() - pageStartUs;
    if (pageUs >= IME_PERF_SLOW_US) {
        ESP_LOGW(IME_TAG, "perf page code='%s' total=%lldus all=%u page=%u fixed=%d width=%d",
                 _code.c_str(), (long long)pageUs, (unsigned)_all.size(),
                 (unsigned)_page.size(), _fixedCandidatePaging ? 1 : 0, _displayWidth);
    }
}

bool IME::pagePrev() {
    if (_curPage <= 0) return false;
    if (_curPage - 1 < (int)_pageStarts.size()) _pageAnchor = _pageStarts[_curPage - 1];
    _curPage--;
    buildPage();
    return true;
}

bool IME::pageNext() {
    if (_curPage + 1 >= (int)_pageStarts.size()) return false;
    _pageAnchor = _pageStarts[_curPage + 1];
    _curPage++;
    buildPage();
    return true;
}

bool IME::commit(int idx, std::string &out, bool bySpace) {
    if (idx < 0 || idx >= (int)_page.size()) return false;
    out = _page[idx];
    if (_vMode || _englishCompose) {
        _lastCommitChar.clear();
        _lastCommitText.clear();
        reset();
        return true;
    }
    if (_deleteMode) {
        bool deleted = false;
        auto eraseMatch = [&](bool requireCode) -> bool {
            for (size_t i = 0; i < _dynamicUserWords.size(); i++) {
                const UserEntry &e = _dynamicUserWords[i];
                if (e.word == out && e.trad == _trad &&
                    (!requireCode || e.code == _code)) {
                    removeDynamicUserWordAt(i);
                    _dynamicUserDirty = true;
                    flushUserDictSaves(false);
                    penalizePredictWord(out, 3);
                    rememberDeletedWord(out);
                    deleted = true;
                    return true;
                }
            }
            return false;
        };
        if (!eraseMatch(true)) {
            eraseMatch(false);
        }
        _statusMessage = deleted ? ("已删除:" + out) : ("未找到动态词:" + out);
        out.clear();
        reset();
        return true;
    }
    int partialRel = _partialStart - _pageStart;
    bool partial = (_remainder.length() > 0 && idx >= partialRel);
    int pLen = pinyinPrefixLen(_code);
    // 大写后缀才拼进输出; 撇号码("xi'an")剩余部分是纯小写+分隔符, 不能当后缀
    bool hasUpperSuffix = false;
    for (int i = pLen; i < (int)_code.length(); i++) {
        if (_code[i] >= 'A' && _code[i] <= 'Z') { hasUpperSuffix = true; break; }
    }
    // Use per-candidate code length from _candLen for continuation
    int candIdx = idx + _pageStart;
    int consumedLen = (candIdx < (int)_candLen.size()) ? _candLen[candIdx] : 0;
    int learnWeight = 1 + std::min(_curPage, 2);
    bool candContinue = (!partial && consumedLen > 0
                         && consumedLen < (int)_code.length()
                         && consumedLen <= 17);
    // 前缀命中的多字词: 候选完整码比已输入码长(如打 "fan" 选 seg 表的"翻盖",
    // candLen=6)。此时不能拿 _code 当学习码 —— 否则会给单音节键写一条高 count 的
    // 词组词条, 下次输入这个单字码时它还会借"最近上屏"插到单字前面。
    bool prefixMatchedPhrase = consumedLen > (int)_code.length() &&
                               utf8TextCharCount(out) > 1;
    if (partial || candContinue) {
        // 逐字候选可能来自不同切分(qiangou 的 千=qian、强=qiang), 每组的
        // 消费长度不同; candLen>0 时按它自己算剩余码, 旧的逐字候选(candLen=0)
        // 才共用 _remainder。
        std::string rest = _remainder;
        if (consumedLen > 0 && consumedLen < (int)_code.length())
            rest = _code.substr(consumedLen);
        if (rest.length() == 0 || rest.length() >= _code.length()) {
            _prefix.clear();
            _displayCodeDirty = true;
            _remainder.clear();
            reset();
            return true;
        }
        _prefix += out;
        _displayCodeDirty = true;
        _code = rest;
        _remainder.clear();
        _partialStart = 0;
        _maxMatchLen = 0;
        out.clear();
        lookup();
        return false;
    }
    if (_prefix.length() > 0) {
        std::string learnCode = _codeOrig;
        _prefix += out;
        _recentSingleCommits.clear();
        if (hasUpperSuffix) _prefix += _code.substr(pLen);
        _displayCodeDirty = true;
        if (!hasUpperSuffix) {
            bumpFrequency(learnCode, _prefix, learnWeight);
            for (auto &code : alternateLearningCodes(learnCode)) bumpFrequency(code, _prefix);
            rememberReplacementPreference(learnCode, _prefix);
            rememberRecentCommit(learnCode, _prefix);
            rememberLastLearning(learnCode, _prefix);
        }
        out = _prefix;
    } else {
        std::string learnCode = _code;
        if (hasUpperSuffix) out += _code.substr(pLen);
        if (!hasUpperSuffix && !prefixMatchedPhrase) {
            bumpFrequency(learnCode, out, learnWeight);
            for (auto &code : alternateLearningCodes(learnCode)) bumpFrequency(code, out);
            learnAutoPhraseFromSingle(learnCode, out);
            rememberReplacementPreference(learnCode, out);
            rememberRecentCommit(learnCode, out);
            rememberLastLearning(learnCode, out);
        } else {
            _recentSingleCommits.clear();
        }
    }
    _prefix.clear();
    _displayCodeDirty = true;
    _codeOrig.clear();
    std::string predictKey = predictKeyForCommittedText(out);
    rememberCommittedText(out);
    reset();
    beginPredict(predictKey, bySpace);
    return true;
}

bool IME::handleFullwidthPunct(int key, std::string &out) {
    // Map ASCII punctuation to fullwidth equivalents when IME is active
    // Only convert specific punctuation, others remain half-width
    auto punctDone = [&]() {
        _recentSingleCommits.clear();
        return true;
    };
    if (_lastAsciiCommitUs > 0 && esp_timer_get_time() - _lastAsciiCommitUs < 8000000 &&
        (key == '.' || key == ',' || key == ':' || key == ';' || key == '!' || key == '?' ||
         key == '-' || key == '/' || key == '@')) {
        out.assign(1, (char)key);
        return punctDone();
    }
    switch (key) {
    case ',':  out = "，"; return punctDone(); // ，
    case '.':  out = "。"; return punctDone(); // 。
    case '?':  out = "？"; return punctDone(); // ？
    case ';':  out = "；"; return punctDone(); // ；
    case ':':  out = "："; return punctDone(); // ：
    case '!':  out = "！"; return punctDone(); // ！
    case '(':  out = "（"; return punctDone(); // （
    case ')':  out = "）"; return punctDone(); // ）
    case '[':  out = "【"; return punctDone(); // 【
    case ']':  out = "】"; return punctDone(); // 】
    case '{':  out = "「"; return punctDone(); // 「
    case '}':  out = "」"; return punctDone(); // 」
    case '\\': out = "、"; return punctDone(); // 、
    case '^':  out = "……"; return punctDone(); // ……
    case '<':  out = "《"; return punctDone(); // 《
    case '>':  out = "》"; return punctDone(); // 》
    case '`':  out = "·"; return punctDone(); // ·
    case '_':  out = "——"; return punctDone(); // ——
    case '$':  out = "¥"; return punctDone(); // ¥
    case '\'':
        // Single quote pairing: first press = ‘, second press = ’
        if (_singleQuoteOpen) {
            out = "’";
            _singleQuoteOpen = false;
        } else {
            out = "‘";
            _singleQuoteOpen = true;
        }
        return punctDone();
    case '"':
        // Double quote pairing: first press = “, second press = ”
        if (_doubleQuoteOpen) {
            out = "”";
            _doubleQuoteOpen = false;
        } else {
            out = "“";
            _doubleQuoteOpen = true;
        }
        return punctDone();
    default:   return false; // Other characters remain half-width
    }
}

bool IME::handleFullwidthChar(int key, std::string &out) {
    // Fullwidth mode: map ASCII letters, digits, space, and remaining symbols to fullwidth
    if (key >= 'A' && key <= 'Z') {
        // U+FF21 = fullwidth A
        uint32_t cp = 0xFF21 + (key - 'A');
        appendUtf8(cp, out);
        return true;
    }
    if (key >= 'a' && key <= 'z') {
        // U+FF41 = fullwidth a
        uint32_t cp = 0xFF41 + (key - 'a');
        appendUtf8(cp, out);
        return true;
    }
    if (key >= '0' && key <= '9') {
        // U+FF10 = fullwidth 0
        uint32_t cp = 0xFF10 + (key - '0');
        appendUtf8(cp, out);
        return true;
    }
    if (key == ' ') {
        // U+3000 = ideographic space (fullwidth space)
        appendUtf8(0x3000, out);
        return true;
    }
    // Remaining printable ASCII not already handled by handleFullwidthPunct
    if (key >= 0x21 && key <= 0x7E) {
        // U+FF01 = fullwidth !, offset from '!' is key - 0x21
        uint32_t cp = 0xFF01 + (key - 0x21);
        appendUtf8(cp, out);
        return true;
    }
    return false;
}

// 数字 1..9 对应的字母。翻译（handleKey）和候选条标签（ui_helpers）都读这一份，
// 两处各写一遍，改字母集时迟早对不上。
const char *IME::letterSelKeys() { return "qwertyuio"; }

// ── 功能键上屏: 可选功能键表(设置页循环顺序与候选条符号共用) ─────────────
struct FuncKeyOption { const char *key; const char *label; const char *symbol; };
static const FuncKeyOption kFuncKeyOptions[] = {
    {"lctrl",  "左Ctrl",  "L^"},
    {"rctrl",  "右Ctrl",  "R^"},
    {"lalt",   "左Alt",   "L⌥"},
    {"ralt",   "右Alt",   "R⌥"},
    {"lwin",   "左Win",   "L⊞"},
    {"rwin",   "右Win",   "R⊞"},
    {"space",  "空格",    "␣"},
    {"tab",    "Tab",     "⭾"},
    {"lshift", "左Shift", "L⇧"},
    {"rshift", "右Shift", "R⇧"},
};
static const int kFuncKeyOptionCount = (int)(sizeof(kFuncKeyOptions) / sizeof(kFuncKeyOptions[0]));

int IME::funcKeyOptionCount() { return kFuncKeyOptionCount; }
const char *IME::funcKeyOptionKey(int idx) {
    if (idx < 0 || idx >= kFuncKeyOptionCount) idx = 0;
    return kFuncKeyOptions[idx].key;
}
const char *IME::funcKeyOptionLabel(int idx) {
    if (idx < 0 || idx >= kFuncKeyOptionCount) idx = 0;
    return kFuncKeyOptions[idx].label;
}
const char *IME::funcKeyOptionSymbol(int idx) {
    if (idx < 0 || idx >= kFuncKeyOptionCount) idx = 0;
    return kFuncKeyOptions[idx].symbol;
}
int IME::funcKeyOptionIndex(const char *key) {
    if (!key || !*key) return 0;
    for (int i = 0; i < kFuncKeyOptionCount; i++)
        if (strcmp(key, kFuncKeyOptions[i].key) == 0) return i;
    return 0;
}

static bool funcKeyEventMatches(const char *opt, int key) {
    if (!opt) return false;
    if (strcmp(opt, "space") == 0) return key == ' ';
    if (strcmp(opt, "tab") == 0) return key == '\t';
    if (strcmp(opt, "lctrl") == 0) return key == KEY_MOD_TAP_LCTRL;
    if (strcmp(opt, "rctrl") == 0) return key == KEY_MOD_TAP_RCTRL;
    if (strcmp(opt, "lalt") == 0) return key == KEY_MOD_TAP_LALT;
    if (strcmp(opt, "ralt") == 0) return key == KEY_MOD_TAP_RALT;
    if (strcmp(opt, "lwin") == 0) return key == KEY_MOD_TAP_LGUI;
    if (strcmp(opt, "rwin") == 0) return key == KEY_MOD_TAP_RGUI;
    if (strcmp(opt, "lshift") == 0) return key == KEY_LSHIFT_TAP;
    if (strcmp(opt, "rshift") == 0) return key == KEY_RSHIFT_TAP;
    return false;
}

// 只有这十种按键才可能是功能键上屏键; 先粗筛避免普通字母热路径读设置。
static bool isFuncCommitEventKey(int key) {
    return key == ' ' || key == '\t' || key == KEY_LSHIFT_TAP || key == KEY_RSHIFT_TAP ||
           (key >= KEY_MOD_TAP_LCTRL && key <= KEY_MOD_TAP_RCTRL);
}

bool IME::funcCommitEnabled() const {
    return g_settings.imeFuncCommit();
}

int IME::funcCommitSlotForKey(int key) const {
    if (!isFuncCommitEventKey(key)) return -1;
    for (int s = 0; s < FUNC_COMMIT_SLOTS; s++) {
        std::string k = g_settings.imeFuncCommitKey(s);
        if (funcKeyEventMatches(k.c_str(), key)) return s;
    }
    return -1;
}

std::string IME::funcCommitSymbol(int slot) const {
    std::string k = g_settings.imeFuncCommitKey(slot);
    return funcKeyOptionSymbol(funcKeyOptionIndex(k.c_str()));
}

bool IME::funcCommitWillConsume(int key) const {
    if (!_active || _page.empty() || !funcCommitEnabled()) return false;
    return funcCommitSlotForKey(key) >= 0;
}

// 这一次按键是不是设置里配的"字母选字按键"。只有 Tab 和六种修饰键单击两种可能，
// 调用处先按键码粗筛，避免在按键热路径上每次查一遍设置。
static bool isLetterSelArmKey(int key) {
    const std::string k = g_settings.letterSelKey();
    if (k.empty() || k == "off") return false;
    switch (key) {
    case '\t':             return k == "tab";
    case KEY_MOD_TAP_LCTRL: return k == "lctrl";
    case KEY_MOD_TAP_LGUI:  return k == "lwin";
    case KEY_MOD_TAP_LALT:  return k == "lalt";
    case KEY_MOD_TAP_RALT:  return k == "ralt";
    case KEY_MOD_TAP_RGUI:  return k == "rwin";
    case KEY_MOD_TAP_RCTRL: return k == "rctrl";
    default: return false;
    }
}

// 联想候选项上屏(idx 为当前页内下标, 0 起)。数字键与功能键上屏共用。
bool IME::commitPredictCandidate(int idx, std::string &out, bool afterSpace) {
    if (idx < 0 || idx >= (int)_page.size()) return false;
    int candIdx = _pageStart + idx;
    std::string predKey = (candIdx >= 0 && candIdx < (int)_predictCandidateKeys.size() &&
                           !_predictCandidateKeys[candIdx].empty())
        ? _predictCandidateKeys[candIdx] : _predChar;
    out = _page[idx];
    int learnWeight = 4 + std::min(_curPage, 2);
    _predicting = false;
    bumpPredictFrequency(predKey, out, false, learnWeight);
    rememberReplacementPreference(predKey, out);
    rememberLastLearning(predKey, out);
    rememberCommittedText(out);
    beginPredict(predictKeyForCommittedText(out), afterSpace);
    return true;
}

bool IME::handleFuncCommit(int slot, std::string &out) {
    _letterSelArmed = false;
    if (slot < 0 || slot >= FUNC_COMMIT_SLOTS) return true;
    // 候选区存在但该槽位没有候选(例如只剩两个候选中按了 5 号功能键): 吃掉按键不上屏。
    if (slot >= (int)_page.size()) return true;
    if (_predicting) return commitPredictCandidate(slot, out, false);
    commit(slot, out);
    return true;
}

int IME::effectivePageSize() const {
    int n = _pageSize;
    if (funcCommitEnabled() && n > FUNC_COMMIT_SLOTS) n = FUNC_COMMIT_SLOTS;
    if (n < 1) n = 1;
    return n;
}

bool IME::handleKey(int key, std::string &out) {
    if (!_active) return false;
    // 这里原先每次按键都调 flushUserDictSaves(false) 顺手落盘。落盘已改由主循环的
    // 空闲 tick 触发(flushUserDictSavesIdle), 按键路径只标脏, 不再碰 SD。

    // ── 功能键上屏 ────────────────────────────────────────────────────
    // 有候选区且该键被配置为某个候选项的功能键时, 优先当作选字上屏; 没有候选
    // 时放行给原有分支/界面, 保持它的快捷功能(如左Shift 切临时英文)。
    if (isFuncCommitEventKey(key) && funcCommitEnabled() && !_page.empty()) {
        const int slot = funcCommitSlotForKey(key);
        if (slot >= 0) return handleFuncCommit(slot, out);
    }

    // ── 字母选字（设置 → 字母选字按键；40% 配列没有独立数字键）──
    // 放在所有分支之前，因为它要改的正是"这一次按键被当成哪个键"：待选期间 q..o 就是
    // 1..9，下面的数字选字分支原样生效。反向的取消也不用另写：任何一次按键都会清旗
    //（退格/回车/Esc 因此天然就是取消）。
    if (key == '\t' || (key >= KEY_MOD_TAP_LCTRL && key <= KEY_MOD_TAP_RCTRL)) {
        if (isLetterSelArmKey(key)) {
            // 只在"候选真的是靠数字键选"的状态里开：有候选、且不在 v 模式/联想/删除态。
            // 候选模式下开关式，再按一下取消；没有候选时 Tab 保持原来的语义。
            const bool selState = letterSelTapAvailable();
            if (selState) {
                _letterSelArmed = !_letterSelArmed;
                return true;
            }
        }
    }
    if (_letterSelArmed) {
        _letterSelArmed = false;   // 一次性：不管这一下选中没有，待选都用掉了
        // 只翻译 ASCII 字母（Shift+q 打出来的 'Q' 同样算选字）；翻页/方向等 >0x7F 的
        // 键码不碰，非 q..o 的键照常往下走（当拼音字母接着打）。
        if (key > 0 && key < 0x80) {
            const char *letters = letterSelKeys();
            const char c = (char)tolower((unsigned char)key);
            for (int i = 0; letters[i]; i++) {
                if (c == letters[i]) { key = '1' + i; break; }
            }
        }
    }
    if (_english && !_englishCompose) {
        if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')) {
            _englishCompose = true;
            _code = (char)key;
            _displayCodeDirty = true;
            lookupEnglishMode();
            return true;
        }
        return false;
    }
    if (_englishCompose) {
        if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
            key == '\'' || key == '-' || key == '_') {
            if ((int)_code.length() < 32) {
                _code += (char)key;
                _displayCodeDirty = true;
                lookupEnglishMode();
            }
            return true;
        }
        if (key >= '1' && key <= '9') { commit(key - '1', out); return true; }
        if (key == ' ') {
            if (_page.size() > 0) commit(0, out);
            else { out = _code; _lastCommitChar.clear(); _lastCommitText.clear(); reset(); }
            return true;
        }
        if (key == '\n') { out = _code; _lastCommitChar.clear(); _lastCommitText.clear(); reset(); return true; }
        if (isAsciiPunctKey(key)) {
            if (_page.size() > 0) commit(0, out);
            else { out = _code; _lastCommitChar.clear(); _lastCommitText.clear(); reset(); }
            out += (char)key;
            return true;
        }
        if (key == '\b') {
            if (_code.length() > 0) _code.erase(_code.length() - 1);
            _displayCodeDirty = true;
            if (_code.empty()) reset();
            else lookupEnglishMode();
            return true;
        }
        if (key == 27) { reset(); return true; }
        if (isEnglishPagePrevKey(key)) { pagePrev(); return true; }
        if (isEnglishPageNextKey(key)) { pageNext(); return true; }
        if (_page.size() > 0) commit(0, out);
        else { out = _code; _lastCommitChar.clear(); _lastCommitText.clear(); }
        reset();
        return true;
    }
    if (_vMode) {
        // 翻页键先于裸 v 标点直出与编码输入: 裸 v 及各类 v 命令统一用 , . 翻页。
        // 日期输入中的 . 作为分隔符保留(无候选且不是 / 命令时仍进编码)。
        if (isVModePagePrevKey(key)) { pagePrev(); return true; }
        if (isVModePageNextKey(key)) {
            if (key == '.' && _page.empty() && _code.length() > 1 && _code[1] != '/') {
                if ((int)_code.length() < 32) {
                    _code += '.';
                    _displayCodeDirty = true;
                    lookupVMode();
                }
                return true;
            }
            pageNext();
            return true;
        }
        if (_code == "v" && key >= 0x21 && key <= 0x7E &&
            !((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
              (key >= '0' && key <= '9') || key == '/')) {
            out.assign(1, (char)key);
            _lastCommitChar.clear();
            _lastCommitText.clear();
            reset();
            return true;
        }
        // 数字键直选候选: v/字母编码(含闭合 v/编码/ 与命令 v/t/ v/d/ v/w/)
        // 以及英文/完整日期编码。裸 v 下数字键继续进编码, 保留 v2026.9.7 日期
        // 快捷输入和数字模式 v123 转换; 数字/日期未输完也不拦截。
        bool vDigitSel = false;
        if (!_page.empty() && _code.length() > 1) {
            if (_code[1] == '/') {
                std::string q = _code.substr(2);
                if (!q.empty() && q.back() == '/') q.pop_back();
                vDigitSel = !q.empty();
                for (char c : q) {
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) { vDigitSel = false; break; }
                }
            } else {
                std::string body = _code.substr(1);
                bool allAlpha = !body.empty();
                for (char c : body) {
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) { allAlpha = false; break; }
                }
                int y = 0, m = 0, d = 0;
                bool isDate = parseDateParts(body, y, m, d);
                vDigitSel = allAlpha || isDate;
            }
        }
        if (vDigitSel && key >= '1' && key <= '9') { commit(key - '1', out); return true; }
        if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z') ||
            (key >= '0' && key <= '9') || key == '.' || key == '-' ||
            key == '/' || key == '!') {
            if ((int)_code.length() < 32) {
                _code += (char)key;
                _displayCodeDirty = true;
                lookupVMode();
            }
            return true;
        }
        if (key == IME_KEY_LEFT) {
            if (!_page.empty()) _sel = (_sel + (int)_page.size() - 1) % (int)_page.size();
            return true;
        }
        if (key == IME_KEY_RIGHT) {
            if (!_page.empty()) _sel = (_sel + 1) % (int)_page.size();
            return true;
        }
        if (key == ' ') {
            if (_page.size() > 0) commit(_sel, out);
            else { out = _code.length() > 1 ? _code.substr(1) : ""; _lastCommitChar.clear(); _lastCommitText.clear(); reset(); }
            return true;
        }
        if (key == '\n') {
            out = _page.size() > 0 ? _page[_sel] : (_code.length() > 1 ? _code.substr(1) : "");
            _lastCommitChar.clear();
            _lastCommitText.clear();
            reset();
            return true;
        }
        if (key == '\b') {
            if (_code.length() > 1) {
                _code.erase(_code.length() - 1);
                _displayCodeDirty = true;
                lookupVMode();
            } else reset();
            return true;
        }
        if (key == 27) { reset(); return true; }
        return true;
    }
    if (_predicting) {
        if (key == 0x04) {
            if (!_page.empty()) {
                std::string word = _page[0];
                std::string rejectKey = (_pageStart >= 0 && _pageStart < (int)_predictCandidateKeys.size() &&
                                         !_predictCandidateKeys[_pageStart].empty())
                    ? _predictCandidateKeys[_pageStart] : _predChar;
                rejectPredictWord(rejectKey, word);
                for (int i = (int)_all.size() - 1; i >= 0; i--) {
                    if (_all[i] == word) {
                        _all.erase(_all.begin() + i);
                        if (i < (int)_candLen.size()) _candLen.erase(_candLen.begin() + i);
                        if (i < (int)_candidateWidths.size()) _candidateWidths.erase(_candidateWidths.begin() + i);
                        if (i < (int)_predictCandidateKeys.size())
                            _predictCandidateKeys.erase(_predictCandidateKeys.begin() + i);
                    }
                }
                _candidateHashCount = 0;
                _pageAnchor = std::min(_pageStart, std::max(0, (int)_all.size() - 1));
                if (_all.empty()) reset();
                else buildPage();
            }
            return true;
        }
        if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')) {
            _predicting = false;
            char cl = (char)tolower(key);
            if (!_deleteMode && !_lfMode && key >= 'A' && key <= 'Z') {
                _englishCompose = true;
                _code = (char)key;
                _displayCodeDirty = true;
                lookupEnglishMode();
                return true;
            }
            if (!_deleteMode && !_lfMode && cl == 'v') {
                _vMode = true;
                _vModeKind = currentVModeKind();
                _code = "v";
                _displayCodeDirty = true;
                lookupVMode();
                return true;
            }
#if PJOURNAL_IME_ENABLE_LIANGFEN
            if (!_deleteMode && !_lfMode && cl == 'u') {
                loadLfDict();
                if (_lfBlob) { _lfMode = true; _maxCode = 12; return true; }
            }
#endif
            _code = (char)key;
            _displayCodeDirty = true;
            lookup();
            return true;
        }
        if (key >= '1' && key <= '9') {
            commitPredictCandidate(key - '1', out, false);
            return true;
        }
        if (key == ' ') {
            commitPredictCandidate(0, out, true);
            return true;
        }
        if (isAsciiPunctKey(key) && key != '-' && key != '=') {
            out = imePunctForKey(key);
            _predicting = false;
            clearLearningContext();
            return true;
        }
        if (isPredictPagePrevKey(key)) { pagePrev(); return true; }
        if (isPredictPageNextKey(key)) { pageNext(); return true; }
        if (key == '\b' || key == 0x7F) {
            reset();
            return false;
        }
        if (key == '\n') {
            reset();
            clearLearningContext();
            return false;
        }
        if (key == 27) {
            _predicting = false;
            clearLearningContext();
            return true;
        }
        _predicting = false;
        return false;
    }
    // In fullwidth mode with no composition, output letters/digits/space as fullwidth
    if (_fullwidth && _code.length() == 0 && !_deleteMode && !_lfMode && !_vMode) {
        if (((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')) ||
            (key >= '0' && key <= '9') || key == ' ') {
            bool handled = handleFullwidthChar(key, out);
            if (handled) clearLearningContext();
            return handled;
        }
    }
    if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')) {
        char cl = (char)tolower(key);
        char c = (char)key;
        if (_code.length() == 0 && !_deleteMode && !_lfMode && key >= 'A' && key <= 'Z') {
            _englishCompose = true;
            _code = (char)key;
            _displayCodeDirty = true;
            lookupEnglishMode();
            return true;
        }
        if (_code.length() == 0 && !_deleteMode && !_lfMode && cl == 'v') {
            _vMode = true;
            _vModeKind = currentVModeKind();
            _code = "v";
            _displayCodeDirty = true;
            lookupVMode();
            return true;
        }
#if PJOURNAL_IME_ENABLE_LIANGFEN
        if (_code.length() == 0 && !_deleteMode && !_lfMode && cl == 'u') {
            loadLfDict();
            if (_lfBlob) { _lfMode = true; _maxCode = 12; return true; }
        }
#endif
        if ((int)_code.length() < _maxCode) {
            _code += c;
            _displayCodeDirty = true;
            lookup();
        }
        return true;
    }
    if (_code.length() == 0) {
        if (handleFullwidthPunct(key, out)) { clearLearningContext(); return true; }
        if (_fullwidth && handleFullwidthChar(key, out)) { clearLearningContext(); return true; }
        return false;
    }
    // 单引号编码分词: 拼音模式下 ' 显式分隔音节(如 xi'an); 两分模式保留翻页
    if (key == '\'' && !_lfMode) {
        if (_code.back() == '\'') return true;
        if ((int)_code.length() < _maxCode) {
            _code += '\'';
            _displayCodeDirty = true;
            lookup();
        }
        return true;
    }
    if (key >= '1' && key <= '9') {
        commit(key - '1', out);
        return true;
    }
    if (key == ' ') {
        if (_page.size() > 0) commit(_highlightSelectMode ? _sel : 0, out, true);
        else if (!_deleteMode && !_lfMode) {
            out = _code + " ";
            clearLearningContext();
            reset();
        } else {
            _statusMessage = "无候选:" + _code;
            reset();
        }
        return true;
    }
    if (key == '\n') {
        if (_highlightSelectMode && _page.size() > 0) {
            commit(_sel, out);
        } else {
            out = _code;
            clearLearningContext();
            reset();
        }
        return true;
    }
    if (key == '\b') {
        _recentSingleCommits.clear();
        if (_prefix.length() > 0) {
            _code = _codeOrig;
            if (_code.length() > 0) {
                _code.erase(_code.length() - 1);
            }
            _prefix.clear();
            _remainder.clear();
            _partialStart = 0;
            _maxMatchLen = 0;
            _displayCodeDirty = true;
            if (_code.length() == 0) reset();
            else lookup();
        } else if (_code.length() > 0) {
            _code.erase(_code.length() - 1);
            _displayCodeDirty = true;
            if (_code.length() == 0) reset();
            else lookup();
        }
        return true;
    }
    if (key == 27) {
        clearLearningContext();
        reset();
        return true;
    }
    if (_highlightSelectMode && key == IME_KEY_LEFT) {
        if (!_page.empty()) _sel = (_sel + (int)_page.size() - 1) % (int)_page.size();
        return true;
    }
    if (_highlightSelectMode && key == IME_KEY_RIGHT) {
        if (!_page.empty()) _sel = (_sel + 1) % (int)_page.size();
        return true;
    }
    if (isStandardPagePrevKey(key)) { pagePrev(); return true; }
    if (isStandardPageNextKey(key)) { pageNext(); return true; }
    if (_page.size() > 0) {
        commit(0, out);
        return true;
    }
    reset();
    return true;
}
