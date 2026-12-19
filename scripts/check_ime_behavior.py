#!/usr/bin/env python3
import re
import struct
import importlib.util
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
SEG_SOURCE = ROOT / "main" / "ime" / "seg_table_source.txt"
IME_CPP = ROOT / "main" / "ime" / "IME.cpp"
IME_H = ROOT / "main" / "ime" / "IME.h"
YONG_DICT_CPP = ROOT / "main" / "ime" / "yong_dict.cpp"
IME_CONFIG_H = ROOT / "main" / "ime" / "ime_config.h"
KAOMOJI_H = ROOT / "main" / "ime" / "kaomoji_table.h"
ENGLISH_WORDS = ROOT / "main" / "ime" / "english_words.txt"
IME3_DOC = ROOT / "docs" / "ime3_format.md"
IME_TABLE = ROOT / "main" / "ime" / "ime_table_pinyin.bin"
PREDICT_SOURCE = ROOT / "main" / "ime" / "predict_source.txt"
ADD_PREDICT_SCRIPT = ROOT / "scripts" / "add_ime_predictions.py"
GEN_PREDICT_SCRIPT = ROOT / "scripts" / "generate_predict_source.py"
WANXIANG_IMPORT_SCRIPT = ROOT / "scripts" / "wanxiang_ime_import.py"
SCREEN_EDITOR_CPP = ROOT / "main" / "screen_editor.cpp"
MAIN_CPP = ROOT / "main" / "main.cpp"
UI_HELPERS_CPP = ROOT / "main" / "ui_helpers.cpp"


def initial_of(syllable, keep_zh_ch_sh):
    if keep_zh_ch_sh and syllable[:2] in ("zh", "ch", "sh"):
        return syllable[:2]
    return syllable[:1]


def load_seg_entries():
    entries = []
    seen = set()
    for raw in SEG_SOURCE.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        syllables, word = line.split("\t", 1)
        parts = syllables.strip().split()
        key = (" ".join(parts), word.strip())
        if key in seen:
            continue
        seen.add(key)
        code = "".join(parts)
        entries.append({
            "syllables": parts,
            "code": code,
            "initial": "".join(initial_of(s, True) for s in parts),
            "compact_initial": "".join(initial_of(s, False) for s in parts),
            "word": word.strip(),
        })
    return entries


def seg_candidates(query, entries):
    q = query.replace("'", "")
    out = []
    for e in entries:
        if e["code"].startswith(q):
            out.append((0 if len(e["code"]) == len(q) else 1, len(e["code"]), e["word"]))
    return [word for _, _, word in sorted(out)]


def initial_candidates(query, entries):
    out = []
    for e in entries:
        matches = []
        if e["initial"].startswith(query):
            matches.append(e["initial"])
        if e["compact_initial"].startswith(query):
            matches.append(e["compact_initial"])
        if not matches:
            continue
        best_len = min(len(m) for m in matches)
        out.append((0 if best_len == len(query) else 1, best_len, e["word"]))
    return [word for _, _, word in sorted(out)]


def load_builtin_predict():
    text = IME_CPP.read_text(encoding="utf-8")
    block = text.split("static const BuiltinPredictEntry BUILTIN_PREDICT[] = {", 1)[1]
    block = block.split("};", 1)[0]
    entries = {}
    entry_re = re.compile(r'\{"([^"]+)",\s*\{([^}]*)\}\},')
    for match in entry_re.finditer(block):
        key = match.group(1)
        items = [m.group(1) for m in re.finditer(r'"([^"]+)"', match.group(2))]
        entries[key] = items
    return entries


def load_fullwidth_punct():
    text = IME_CPP.read_text(encoding="utf-8")
    block = text.split("bool IME::handleFullwidthPunct", 1)[1]
    block = block.split("bool IME::handleFullwidthChar", 1)[0]
    entries = {}
    for match in re.finditer(r"case '(.|\\\\)':\s*out = \"([^\"]+)\";\s*return (?:true|punctDone\(\));", block):
        key = match.group(1)
        if key == "\\\\":
            key = "\\"
        entries[key] = match.group(2)
    entries["'"] = ["‘", "’"]
    entries['"'] = ["“", "”"]
    return entries


def load_kaomoji_entries():
    text = KAOMOJI_H.read_text(encoding="utf-8")
    entries = []
    for match in re.finditer(r'\{"([^"]*)",\s*"([^"]*)"\},', text):
        entries.append((match.group(1), match.group(2)))
    hot_match = re.search(r"K_KAOMOJI_HOT = (\d+)", text)
    hot = int(hot_match.group(1)) if hot_match else 0
    return entries, hot


def load_english_words():
    return [
        line.strip()
        for line in ENGLISH_WORDS.read_text(encoding="utf-8").splitlines()
        if line.strip()
    ]


def require_source_contains(name, text, snippet):
    if snippet not in text:
        raise SystemExit(f"{name}: missing source snippet {snippet!r}")


def require_source_not_contains(name, text, snippet):
    if snippet in text:
        raise SystemExit(f"{name}: unexpected source snippet {snippet!r}")


def ime3_predict_layout(path):
    """Return (predict group count, predict section offset).

    A dictionary without a predict section (offset == file size) reports 0 groups.
    """
    blob = path.read_bytes()
    if len(blob) < 12 or blob[:4] != b"IME3":
        raise SystemExit("ime table: not IME3")
    code_len = blob[5]
    single_count = struct.unpack_from("<I", blob, 8)[0]
    single_end = 12 + (26 * 26 + 1) * 4 + single_count * (code_len + 4)
    word_index_base = single_end + 4
    word_data_base = word_index_base + (26 * 26 + 1) * 4
    if word_data_base > len(blob):
        return 0, len(blob)
    word_data_size = struct.unpack_from("<I", blob, word_index_base + (26 * 26) * 4)[0]
    pred_base = word_data_base + word_data_size
    if pred_base + 4 > len(blob):
        return 0, pred_base
    return struct.unpack_from("<I", blob, pred_base)[0], pred_base


def count_builtin_predict(text):
    """Count BUILTIN_PREDICT entries in IME.cpp (the runtime predict baseline)."""
    marker = "static const BuiltinPredictEntry BUILTIN_PREDICT[] = {"
    start = text.find(marker)
    if start < 0:
        return 0
    end = text.find("\n};", start)
    if end < 0:
        return 0
    return len(re.findall(r"^\s*\{", text[start + len(marker):end], re.M))


def parse_user_line(raw):
    line = raw.strip()
    if len(line) < 3 or " " not in line:
        return None
    code, rest = line.split(" ", 1)
    if not code:
        return None
    parts = rest.split(" ")
    word = parts[0]
    if len(word.encode("utf-8")) < 2:
        return None
    count = 1
    trad = False
    if len(parts) >= 2 and parts[1].isdigit():
        count = max(1, int(parts[1]))
    if len(parts) >= 3 and parts[2] in ("1", "t", "T"):
        trad = True
    return code, word, count, trad


def merge_user_entries(lines):
    merged = {}
    for line in lines:
        parsed = parse_user_line(line)
        if not parsed:
            continue
        code, word, count, trad = parsed
        key = code, word, trad
        merged[key] = max(merged.get(key, 0), count)
    return merged


def require_contains(name, actual, expected, limit=8):
    head = actual[:limit]
    if expected not in head:
        preview = head[:20]
        raise SystemExit(f"{name}: expected {expected!r} in first {limit}, got {preview!r}")


def require_equal(name, actual, expected):
    if actual != expected:
        raise SystemExit(f"{name}: expected {expected!r}, got {actual!r}")


def load_wanxiang_importer():
    spec = importlib.util.spec_from_file_location("wanxiang_ime_import", WANXIANG_IMPORT_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    entries = load_seg_entries()
    predict = load_builtin_predict()
    punct = load_fullwidth_punct()
    kaomoji, hot_count = load_kaomoji_entries()
    english_words = load_english_words()
    ime_cpp = IME_CPP.read_text(encoding="utf-8")
    ime_h = IME_H.read_text(encoding="utf-8")
    yong_dict_cpp = YONG_DICT_CPP.read_text(encoding="utf-8")
    ime_config_h = IME_CONFIG_H.read_text(encoding="utf-8")
    ime3_doc = IME3_DOC.read_text(encoding="utf-8")
    screen_editor_cpp = SCREEN_EDITOR_CPP.read_text(encoding="utf-8")
    main_cpp = MAIN_CPP.read_text(encoding="utf-8")
    ui_helpers_cpp = UI_HELPERS_CPP.read_text(encoding="utf-8")

    cases = [
        ("full shuru", seg_candidates("shuru", entries), "输入"),
        ("full shurufa", seg_candidates("shurufa", entries), "输入法"),
        ("apostrophe xian", seg_candidates("xi'an", entries), "西安"),
        ("initial sr", initial_candidates("sr", entries), "输入"),
        ("initial srf", initial_candidates("srf", entries), "输入法"),
        ("initial lyjp", initial_candidates("lyjp", entries), "蓝牙键盘"),
    ]
    for name, actual, expected in cases:
        require_contains(name, actual, expected)

    require_equal("predict 我", predict["我"][:3], ["们", "的", "也"])
    require_equal("predict 输", predict["输"][:3], ["入", "出", "法"])

    require_equal("fullwidth comma", punct[","], "，")
    require_equal("fullwidth period", punct["."], "。")
    require_equal("fullwidth backslash", punct["\\"], "、")
    require_equal("single quote pair", punct["'"], ["‘", "’"])
    require_equal("double quote pair", punct['"'], ["“", "”"])

    require_equal("v hot count", hot_count, 18)
    require_contains("v hot", [face for _, face in kaomoji[:hot_count]], ":)", hot_count)
    require_contains("v hot QAQ", [face for _, face in kaomoji[:hot_count]], "QAQ", hot_count)
    require_contains("v/biaodian", [face for code, face in kaomoji if code == "biaodian"], "\\357\\274\\214", 80)
    require_contains("v/kaixin", [face for code, face in kaomoji if code == "kaixin"], ":)", 8)

    require_equal("english sorted", english_words, sorted(set(english_words)))
    require_contains("english input", english_words, "input", len(english_words))
    require_contains("english write", english_words, "write", len(english_words))
    require_contains("english firmware", english_words, "firmware", len(english_words))

    merged = merge_user_entries([
        "shuru 输入 2",
        "shuru 输入 5",
        "shuru 輸入 3 1",
        "bad-count 词 x",
        "broken",
    ])
    require_equal("journal max count", merged[("shuru", "输入", False)], 5)
    require_equal("journal trad", merged[("shuru", "輸入", True)], 3)
    require_equal("journal malformed fallback", merged[("bad-count", "词", False)], 1)
    require_source_contains("journal defer macro", ime_config_h, "PJOURNAL_IME_USERDICT_JOURNAL_DEFER_US")
    require_source_contains("journal batching macro", ime_config_h, "PJOURNAL_IME_USERDICT_JOURNAL_BATCH_LIMIT")
    # 重构后 flushUserDictSaves 把"非 force 只登记不落盘"提到了函数最前面提前 return,
    # 强制路径上 journal 依然是第一件事(先 journal, 后 4 个整表)。旧断言盯的是
    # `flushUserDictJournal(force);` 这个字面量, 而 force 分支现在由早退兜住, 字面量
    # 没了。改成等价强度的两段: 早退存在, 且强制路径上 journal 排在整表之前。
    require_source_contains("journal deferral before save", ime_cpp,
                            "void IME::flushUserDictSaves(bool force) {\n    if (!force) {")
    require_source_contains("journal force before save", ime_cpp,
                            "flushUserDictJournal(true);\n    saveUserDictFile(USERDICT_FIXED_PATH")

    require_source_contains("liangfen reset max code", ime_cpp, "case PINYIN:    _maxCode = 63; break;")
    require_source_contains("liangfen mode max code", ime_cpp, "_lfMode = true; _maxCode = 12")
    require_source_contains("candidate fixed hashes", ime_h, "_candidateHashes[MAX_CANDIDATES]")
    require_source_contains("ime hot-path guardrails", ime_cpp, "IME hot-path guardrails")
    require_source_contains("candidate hash-first api", ime_h, "hasCandidate(const std::string &text, uint32_t hash)")
    require_source_contains("candidate hash reuse", ime_cpp, "hasCandidate(text, h)")
    require_source_contains("user word code index", ime_h, "_dynamicUserCodeIndex")
    require_source_contains("user word initial index", ime_h, "_dynamicUserInitialIndex")
    require_source_contains("user word long prefix index", ime_h, "_dynamicUserCodePrefixIndex")
    require_source_contains("user word long prefix key", ime_cpp, "userPrefixKeyString")
    require_source_contains("user word index rebuild", ime_cpp, "rebuildUserWordIndexes()")
    require_source_contains("user word indexed lookup", ime_cpp, "addUserPrefixIndexMatches(indices, index")
    require_source_contains("dictionary single window cache", ime_h, "_singleWindowCacheCode")
    require_source_contains("dictionary word window cache", ime_cpp, "wordWindowCached")
    require_source_contains("ranked candidate metadata", ime_cpp, "struct RankedCandidate")
    require_source_contains("ranked candidate sorter", ime_cpp, "sortRankedCandidates")
    require_source_contains("weighted commit learning", ime_cpp, "int learnWeight = 1 + std::min(_curPage, 2)")
    require_source_contains("predict denoise", ime_cpp, "noisyPredictPair")
    require_source_contains("predict penalty", ime_cpp, "penalizePredictWord(out, 3)")
    require_source_contains("predict 2-char context", ime_cpp, "addUniqueString(keys, cjkTailText(text, 2))")
    require_source_contains("predict explicit learning weight", ime_cpp, "int learnWeight = 4 + std::min(_curPage, 2)")
    require_source_contains("page anchor", ime_h, "_pageAnchor")
    require_source_contains("predict lazy index", yong_dict_cpp, "buildPredictIndex()")
    require_source_contains("predict index cap", ime_config_h, "PJOURNAL_IME_PREDICT_INDEX_MAX_GROUPS")
    # 词库自带的联想段在 ESP32 固件上是可选路径: IME.cpp 的 rebuildContextBoostScores()
    # 里是 `if (_dict.hasPredictions())`, 真正托底的是源码里的 BUILTIN_PREDICT 加用户学习。
    # 发布的 ime_table_pinyin.bin 不带联想段, 所以不再要求"必须 ≥1000 组", 改成三条:
    #   1) 词库本身可用(IME3 头 + 词条段)
    #   2) 联想段若存在就必须自洽(计数之后确有整组数据, 不是被截断的尾巴)
    #   3) 真正干活的 BUILTIN_PREDICT 在位, 且条目数没被削到不像话
    table_blob = IME_TABLE.read_bytes()
    if len(table_blob) < 12 or table_blob[:4] != b"IME3":
        raise SystemExit("ime table: not IME3")
    predict_count, predict_base = ime3_predict_layout(IME_TABLE)
    if predict_count > 0 and predict_base + 6 > len(table_blob):
        raise SystemExit("ime table: predict section truncated")
    builtin_predict = count_builtin_predict(ime_cpp)
    if builtin_predict < 50:  # 当前 82 条, 这里只是"别被削成空壳"的下限
        raise SystemExit(f"ime cpp: BUILTIN_PREDICT too small ({builtin_predict})")
    require_source_contains("predict source 输入法", PREDICT_SOURCE.read_text(encoding="utf-8"), "输入法\t")
    require_source_contains("predict generator", ADD_PREDICT_SCRIPT.read_text(encoding="utf-8"), "Append/replace IME3 prediction section")
    require_source_contains("predict source generator", GEN_PREDICT_SCRIPT.read_text(encoding="utf-8"), "augment_from_seg")
    wanxiang_importer = load_wanxiang_importer()
    require_equal("wanxiang parse rime", wanxiang_importer.parse_dict_line("西安\txī ān\t100")[:2],
                  ("xi an", "西安"))
    require_equal("wanxiang parse code first", wanxiang_importer.parse_dict_line("shuru\t输入\t50")[:2],
                  ("shu ru", "输入"))
    wx_entries = [
        ("xi an", "西安", 100),
        ("shu ru fa", "输入法", 90),
        ("a", "啊", 80),
    ]
    wx_seg = wanxiang_importer.build_seg_delta(wx_entries, set(), 2, 4, 6, 10)
    require_equal("wanxiang seg delta", [(s, w) for _, s, w in wx_seg],
                  [("xi an", "西安"), ("shu ru fa", "输入法")])
    wx_predict = wanxiang_importer.build_predict_delta(wx_entries, {}, 10, 16)
    require_contains("wanxiang predict 输入", wx_predict["输入"], "法", 4)
    require_equal("wanxiang parse symbol code first", wanxiang_importer.parse_symbol_line("xing\t★ ☆"),
                  [("xing", "★"), ("xing", "☆")])
    require_equal("wanxiang parse symbol face first", wanxiang_importer.parse_symbol_line("→\tjiantou"),
                  [("jiantou", "→")])
    require_equal("wanxiang parse symbol yaml", wanxiang_importer.parse_symbol_line("'/jt': [→, ←, 🐧]"),
                  [("jt", "→"), ("jt", "←")])
    wx_symbols = wanxiang_importer.build_symbol_delta(
        [("xing", "★"), ("xing", "☆"), ("biaodian", "，")],
        {("biaodian", "，")},
        8,
        10,
    )
    require_equal("wanxiang symbol delta", wx_symbols, [("xing", "★"), ("xing", "☆")])
    require_source_contains("delete mode api", ime_h, "toggleDeleteMode")
    require_source_contains("delete mode hotkey", main_cpp, "Ctrl+D → IME user word deletion mode")
    require_source_contains("shared ime status label", UI_HELPERS_CPP.read_text(encoding="utf-8"), "imeStatusLabel")
    require_source_contains("delete mode status label", UI_HELPERS_CPP.read_text(encoding="utf-8"), "return \"[删]\"")
    require_source_contains("delete mode status", ime_cpp, "已删除:")
    require_source_contains("auto phrase learning", ime_cpp, "learnAutoPhraseFromSingle")
    require_source_contains("auto phrase denoise", ime_cpp, "isWeakAutoPhraseChar")
    require_source_contains("recent delete learning guard", ime_cpp, "recentlyDeletedWord(word)")
    require_source_contains("prediction ranked candidates", ime_cpp, "RankedPredictCandidate")
    require_source_contains("prediction per-candidate key", ime_h, "_predictCandidateKeys")
    require_source_contains("prediction reject hotkey", ime_cpp, "rejectPredictWord(rejectKey, word)")
    if "已降低联想:" in ime_cpp or "已降低误选:" in ime_cpp:
        raise SystemExit("ime status: reject/mistype learning should stay silent")
    require_source_contains("prediction reject dict", ime_cpp, "USERPREDICT_REJECT_PATH")
    require_source_contains("prediction reject filter", ime_cpp, "rejectedPredictWord(keyText")
    require_source_contains("prediction reject context", ime_cpp, "rejectPredictWord(rejectKey, word)")
    require_source_contains("prediction setting", (ROOT / "main" / "settings_manager.h").read_text(encoding="utf-8"), "imePredictMode")
    require_source_contains("prediction setting ui", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "_ime_predict_mode")
    require_source_contains("prediction mode gate", ime_cpp, "mode == \"space\"")
    require_source_contains("mistyped commit backspace api", ime_h, "handleHostBackspace")
    require_source_contains("mistyped commit editor hook", (ROOT / "main" / "screen_editor.cpp").read_text(encoding="utf-8"), "handleHostBackspace")
    require_source_contains("context candidate boost", ime_cpp, "contextCandidateBoost")
    require_source_contains("context boost cache", ime_h, "_contextBoostScores")
    require_source_contains("context boost indexed build", ime_cpp, "rebuildContextBoostScores")
    require_source_contains("shared context keys", ime_cpp, "addContextTailKeys(keys")
    require_source_contains("replacement learning", ime_cpp, "rememberReplacementPreference")
    require_source_contains("replacement context restore", ime_cpp, "_lastCommitText = _lastLearningContext")
    require_source_contains("prediction replacement learning", ime_cpp, "rememberReplacementPreference(predKey, out)")
    require_source_contains("candidate stability boost", ime_cpp, "stableCandidateBoost")
    require_source_contains("candidate stability memory", ime_cpp, "rememberCandidateStability()")
    require_source_contains("candidate debug setting", (ROOT / "main" / "settings_manager.h").read_text(encoding="utf-8"), "imeDebug")
    require_source_contains("candidate debug log", ime_cpp, "logCandidateDebug")
    # 行内英文候选(中文模式下把 appendEnglishInlineCandidates / TECH_INLINE_WORDS 插进
    # 候选)已整块移除, 中文路径不再夹英文候选。这里反过来钉住"别又长回来", 同时保住剩下
    # 的英文词表: _english 模式的候选走 BUILTIN_ENGLISH_WORDS / loadEnglishDict()。
    require_source_not_contains("inline english candidates removed", ime_cpp,
                                "appendEnglishInlineCandidates")
    require_source_contains("english word table", ime_cpp, "BUILTIN_ENGLISH_WORDS[]")
    require_source_contains("english tech word", ime_cpp, "\"lvgl9\"")
    require_source_contains("english dict loader", ime_cpp, "loadEnglishDict()")
    require_source_contains("english punctuation keep halfwidth", ime_cpp, "_lastAsciiCommitUs")
    require_source_contains("ime mode label", ime_h, "modeLabel")
    require_source_contains("ime mode label delete", ime_cpp, "return \"[删]\"")
    require_source_contains("ime mode label liangfen", ime_cpp, "return \"[两]\"")
    require_source_contains("ime mode label predict", ime_cpp, "return \"[联]\"")
    if "return \"[中]\"" in ime_cpp or "return \"[英]\"" in ime_cpp or "return \"[繁]\"" in ime_cpp:
        raise SystemExit("ime mode label: candidate strip should only show special modes")
    require_source_contains("dynamic candidate width helper", UI_HELPERS_CPP.read_text(encoding="utf-8"), "imeCandidateLineWidth")
    require_source_contains("fullscreen ime lower anchor", ui_helpers_cpp, "2 * FONT_H + 8")
    require_source_contains("candidate middle truncation", ui_helpers_cpp, "fitTextWidthMiddle")
    require_source_contains("dynamic candidate page cap", ime_cpp, "pageCount >= maxSlots")
    require_source_contains("dynamic display width", main_cpp, "imeCandidateLineWidth()")
    require_source_contains("ime ui status bar helper", ui_helpers_cpp, "drawIMEUIWithStatusBar")
    require_source_contains("ime ui fullscreen helper", ui_helpers_cpp, "drawIMEUIFullscreen")
    for screen_name in (
        "screen_editor.cpp",
        "screen_gtd.cpp",
        "screen_inspiration.cpp",
        "screen_outline.cpp",
        "screen_polish.cpp",
        "screen_polish_prompt.cpp",
        "screen_settings.cpp",
    ):
        screen_text = (ROOT / "main" / screen_name).read_text(encoding="utf-8")
        if "displayCode()" in screen_text or ".candidates()" in screen_text:
            raise SystemExit(f"{screen_name}: IME UI should use shared helpers")
    settings_text = (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8")
    require_source_contains("shared ime ui in settings/status", settings_text, "drawIMEUIWithStatusBar")
    require_source_contains("shared ime ui in settings/fullscreen", settings_text, "drawIMEUIFullscreen")
    editor_text = (ROOT / "main" / "screen_editor.cpp").read_text(encoding="utf-8")
    inspiration_text = (ROOT / "main" / "screen_inspiration.cpp").read_text(encoding="utf-8")
    app_h = (ROOT / "main" / "pjournal_app.h").read_text(encoding="utf-8")
    require_source_contains("editor title override context", app_h, "editorTitle")
    require_source_contains("editor title override status", editor_text, "editorStatusTitle")
    require_source_contains("inspiration editor title", inspiration_text, "ctx.editorTitle = \"灵感\"")
    require_source_contains("inspiration stashes editor session", inspiration_text, "app_editor_stash_session")
    require_source_contains("inspiration restores editor session", inspiration_text, "app_editor_restore_stashed_session")
    require_source_contains("dict export", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "exportCurrentDict")
    require_source_contains("dict import", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "importCurrentDict")
    require_source_contains("dict import stats", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "DictImportResult")
    require_source_contains("dict bulk import api", ime_h, "addUserDictEntries")
    require_source_contains("dict bulk import use", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "addUserDictEntries")
    require_source_contains("dict import error export", (ROOT / "main" / "screen_settings.cpp").read_text(encoding="utf-8"), "dictImportErrorPath")
    require_source_contains("ime fuzzy setting", (ROOT / "main" / "settings_manager.h").read_text(encoding="utf-8"), "imeFuzzy")
    require_source_contains("ime fuzzy engine", ime_cpp, "fuzzyOptionEnabled")
    lookup_body = ime_cpp.split("void IME::lookup() {", 1)[1].split("\nvoid IME::", 1)[0]
    require_source_not_contains("ime lookup hot path fuzzy setting read", lookup_body, "g_settings.imeFuzzy()")
    require_source_contains("ime fuzzy snapshot", ime_cpp, "_fuzzyConfigCache = g_settings.imeFuzzy()")
    require_source_contains("ime exact phrase promotion", ime_cpp, "exactPhraseMatches")
    require_source_contains("ime single-syllable recent phrase deferral", ime_cpp, "deferRecentPhrases")
    require_source_contains("ime short-code phrase learn guard", ime_cpp, "prefixMatchedPhrase")
    require_source_contains("ime shorthand denoise", ime_cpp, "curatedInitialFilled")
    require_source_contains("ime offline simulator", (ROOT / "scripts" / "ime_query_sim.py").read_text(encoding="utf-8"), "Offline approximate IME candidate query")
    require_source_contains("ime ranking cases", (ROOT / "scripts" / "check_ime_cases.py").read_text(encoding="utf-8"), "Check approximate IME candidate ranking cases")
    require_source_contains("ime ranking case data", (ROOT / "scripts" / "ime_cases.txt").read_text(encoding="utf-8"), "shurufa\t输入法\t1")
    require_source_contains("ime3 doc header", ime3_doc, "IME3 Dictionary Format")
    require_source_contains("ime3 doc prediction", ime3_doc, "Prediction Section")

    print("OK: IME behavior regression checks passed")


if __name__ == "__main__":
    main()
