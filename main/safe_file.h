#pragma once

#include <cstddef>
#include <string>

bool safeWriteFile(const std::string &path, const std::string &content);
void repairSafeWriteFile(const std::string &path);
std::string readWholeFile(const std::string &path);
bool fileExists(const std::string &path);
bool ensureDirPath(const std::string &path);

// ── 文本载入上限 ───────────────────────────────────────────────────────
// 编辑器/阅读器会把正文按行拆成 std::vector<std::string>, 每行对象 32B,
// 行 payload 在 16..511B 时还会优先落到内部 RAM(ALWAYSINTERNAL=512)。
// 不设上限时大文件会同时放大行对象、视觉行缓存、Markdown/竖排结构,
// 内部 RAM 耗尽又关了 C++ 异常, 结果是直接 abort 重启。所有把整份
// 文本读进内存的入口都先过这里。
constexpr size_t kTextFileMaxBytes = 256 * 1024;
constexpr size_t kTextFileMaxLines = 8000;
constexpr size_t kTextFileMaxInternalPayload = 32 * 1024;

enum class TextFileStatus {
    Ok,
    NotFound,
    TooLarge,
    TooManyLines,
    TooHeavy,
    IoError,
    UsbBusy,
};

// 校验一段已载入内存的文本是否满足上限。
TextFileStatus checkTextContent(const std::string &content);

// 有限读取: 先 stat 拦超大文件, 再按字节上限分块读, 最后校验行数/短行总量。
// 失败时 out 为空。
TextFileStatus readTextFileLimited(const std::string &path, std::string &out);

const char *textFileStatusMessage(TextFileStatus status);
