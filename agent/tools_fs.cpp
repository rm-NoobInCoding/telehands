// read_file, write_file, edit_file, list_dir, glob, grep, read_chunk, write_chunk
#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include "tools.h"
#include "../common/util.h"
#include "../common/protocol.h"
#include <fstream>
#include <sstream>
#include <mutex>
#include <map>
#include <set>
#include <vector>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <cstring>

namespace fs = std::filesystem;

namespace rc {

namespace {

// ---------------- read-before-write tracking ----------------
// Like Claude Code: an existing file can only be edited/overwritten after it was read
// (or written) in this agent session, and only if nobody changed it since.
std::mutex g_stateMu;
std::map<std::string, fs::file_time_type> g_known;

std::string KeyOf(const fs::path& p) {
    std::string s = U8(p.lexically_normal());
#ifdef _WIN32
    s = ToLowerAscii(s);   // Windows paths are case-insensitive
#endif
    return s;
}

void Remember(const fs::path& p) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return;
    std::lock_guard<std::mutex> lk(g_stateMu);
    g_known[KeyOf(p)] = t;
}

// returns empty string when OK
std::string CheckWritable(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return {};
    if (fs::is_directory(p, ec)) return "Path is a directory: " + PathToUtf8(p);
    auto now = fs::last_write_time(p, ec);
    std::lock_guard<std::mutex> lk(g_stateMu);
    auto it = g_known.find(KeyOf(p));
    if (it == g_known.end())
        return "File exists but has not been read in this session. Call read_file on it first: " + PathToUtf8(p);
    if (it->second != now)
        return "File was modified since it was last read. Call read_file again before changing it: " + PathToUtf8(p);
    return {};
}

// ---------------- text loading with encoding round-trip ----------------
enum class Enc { Utf8, Utf8Bom, Utf16LE, Utf16BE, Ansi };

bool ReadAllBytes(const fs::path& p, std::string& out, std::string& err) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { err = "Cannot open file: " + PathToUtf8(p); return false; }
    std::ostringstream ss; ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool LooksBinary(const std::string& bytes) {
    size_t n = std::min<size_t>(bytes.size(), 8192);
    return std::memchr(bytes.data(), 0, n) != nullptr;
}

std::string Utf16BytesToUtf8(const char* d, size_t bytes, bool bigEndian) {
    std::u16string w(bytes / 2, u'\0');
    for (size_t i = 0; i < w.size(); ++i) {
        unsigned char a = d[2 * i], b = d[2 * i + 1];
        w[i] = bigEndian ? char16_t((a << 8) | b) : char16_t((b << 8) | a);
    }
    return Utf16ToUtf8(w);
}

// Decodes a text file to UTF-8. Fails for binary files.
bool LoadText(const fs::path& p, std::string& text, Enc& enc, std::string& err) {
    std::string b;
    if (!ReadAllBytes(p, b, err)) return false;
    if (b.size() >= 2 && (uint8_t)b[0] == 0xFF && (uint8_t)b[1] == 0xFE) { enc = Enc::Utf16LE; text = Utf16BytesToUtf8(b.data() + 2, b.size() - 2, false); return true; }
    if (b.size() >= 2 && (uint8_t)b[0] == 0xFE && (uint8_t)b[1] == 0xFF) { enc = Enc::Utf16BE; text = Utf16BytesToUtf8(b.data() + 2, b.size() - 2, true); return true; }
    if (b.size() >= 3 && b.compare(0, 3, "\xEF\xBB\xBF") == 0) { enc = Enc::Utf8Bom; text = b.substr(3); return true; }
    if (LooksBinary(b)) { err = "binary"; return false; }
    if (IsValidUtf8(b)) { enc = Enc::Utf8; text = std::move(b); return true; }
    enc = Enc::Ansi;   // legacy 8-bit text: ANSI code page on Windows, Latin-1 on Linux
    text = LegacyToUtf8(b);
    return true;
}

bool SaveText(const fs::path& p, const std::string& text, Enc enc, std::string& err) {
    std::string bytes;
    switch (enc) {
    case Enc::Utf8: bytes = text; break;
    case Enc::Utf8Bom: bytes = "\xEF\xBB\xBF" + text; break;
    case Enc::Utf16LE: case Enc::Utf16BE: {
        std::u16string w = Utf8ToUtf16(text);
        bytes = enc == Enc::Utf16LE ? std::string("\xFF\xFE", 2) : std::string("\xFE\xFF", 2);
        for (char16_t c : w) {
            char lo = char(c & 0xFF), hi = char((c >> 8) & 0xFF);
            if (enc == Enc::Utf16LE) { bytes += lo; bytes += hi; } else { bytes += hi; bytes += lo; }
        }
        break;
    }
    case Enc::Ansi:
        bytes = Utf8ToLegacy(text);
        break;
    }
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) { err = "Cannot open for writing: " + PathToUtf8(p) + " (" + SysErrorText() + ")"; return false; }
    f.write(bytes.data(), (std::streamsize)bytes.size());
    f.close();
    if (!f) { err = "Write failed: " + PathToUtf8(p); return false; }
    return true;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) { if (start < text.size()) lines.push_back(text.substr(start)); break; }
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = nl + 1;
    }
    return lines;
}

std::string ClipLine(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t cut = max;
    while (cut > 0 && (s[cut] & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "... [line truncated]";
}

std::string Numbered(size_t lineNo, const std::string& line) {
    std::string n = std::to_string(lineNo);
    return std::string(n.size() < 6 ? 6 - n.size() : 0, ' ') + n + "\t" + line + "\n";
}

std::string FormatTime(fs::file_time_type t) {
#ifdef _MSC_VER
    auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
#else
    auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(std::chrono::file_clock::to_sys(t));
#endif
    return FormatLocalTime(std::chrono::system_clock::to_time_t(sys), "%Y-%m-%d %H:%M");
}

std::string HumanSize(uintmax_t n) {
    const char* u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)n; int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; ++i; }
    char buf[32]; snprintf(buf, sizeof(buf), i == 0 ? "%.0f %s" : "%.1f %s", v, u[i]);
    return buf;
}

// ---------------- PCRE2 wrapper ----------------
class Regex {
public:
    ~Regex() { if (md_) pcre2_match_data_free(md_); if (code_) pcre2_code_free(code_); }
    bool Compile(const std::string& pattern, uint32_t flags, std::string& err) {
        int ec; PCRE2_SIZE off;
        code_ = pcre2_compile((PCRE2_SPTR)pattern.c_str(), pattern.size(), flags | PCRE2_UTF | PCRE2_MATCH_INVALID_UTF, &ec, &off, nullptr);
        if (!code_) {
            PCRE2_UCHAR buf[256]; pcre2_get_error_message(ec, buf, sizeof(buf));
            err = "Invalid regex at offset " + std::to_string(off) + ": " + (const char*)buf;
            return false;
        }
        pcre2_jit_compile(code_, PCRE2_JIT_COMPLETE);
        md_ = pcre2_match_data_create_from_pattern(code_, nullptr);
        return true;
    }
    bool Find(const char* s, size_t len, size_t start, size_t& mBegin, size_t& mEnd) {
        int rc = pcre2_match(code_, (PCRE2_SPTR)s, len, start, 0, md_, nullptr);
        if (rc < 0) return false;
        PCRE2_SIZE* ov = pcre2_get_ovector_pointer(md_);
        mBegin = ov[0]; mEnd = ov[1];
        return true;
    }
    bool Matches(const std::string& s) { size_t a, b; return Find(s.data(), s.size(), 0, a, b); }
private:
    pcre2_code* code_ = nullptr;
    pcre2_match_data* md_ = nullptr;
};

std::string GlobToRegex(const std::string& g) {
    std::string r = "^";
    int brace = 0;
    for (size_t i = 0; i < g.size(); ++i) {
        char c = g[i];
        if (c == '*') {
            if (i + 1 < g.size() && g[i + 1] == '*') {
                bool slashAfter = i + 2 < g.size() && (g[i + 2] == '/' || g[i + 2] == '\\');
                if (slashAfter) { r += "(?:.*/)?"; i += 2; } else { r += ".*"; i += 1; }
            } else r += "[^/]*";
        } else if (c == '?') r += "[^/]";
        else if (c == '{') { r += "(?:"; ++brace; }
        else if (c == '}' && brace) { r += ")"; --brace; }
        else if (c == ',' && brace) r += "|";
        else if (c == '[') {
            size_t j = g.find(']', i + 1);
            if (j == std::string::npos) { r += "\\["; continue; }
            std::string cls = g.substr(i + 1, j - i - 1);
            if (!cls.empty() && cls[0] == '!') cls[0] = '^';
            r += "[" + cls + "]";
            i = j;
        } else if (c == '/' || c == '\\') r += "/";
        else if (std::strchr(".+()|^$", c)) { r += '\\'; r += c; }
        else r += c;
    }
    return r + "$";
}

#ifdef _WIN32
constexpr uint32_t kGlobFlags = PCRE2_CASELESS;   // Windows file names are case-insensitive
#else
constexpr uint32_t kGlobFlags = 0;
#endif

const std::set<std::string> kSkipDirs = { ".git", "node_modules", ".vs", "__pycache__", ".svn", ".hg" };

bool IsSkippedDir(const fs::path& p) {
    return kSkipDirs.count(ToLowerAscii(U8(p.filename()))) > 0;
}

std::string RelGeneric(const fs::path& p, const fs::path& base) {
    auto s = p.lexically_relative(base).generic_u8string();
    return std::string(s.begin(), s.end());
}

struct Found { fs::path path; fs::file_time_type mtime; };

// Walks `base`, calling fn(entry, relativeGenericPath) for every regular file.
template <class Fn>
void Walk(const fs::path& base, int maxDepth, Fn fn) {
    std::error_code ec;
    fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const auto& e = *it;
        std::error_code ec2;
        if (e.is_directory(ec2)) {
            if (IsSkippedDir(e.path()) || (maxDepth >= 0 && it.depth() >= maxDepth)) it.disable_recursion_pending();
            continue;
        }
        if (!e.is_regular_file(ec2)) continue;
        if (!fn(e, RelGeneric(e.path(), base))) break;
    }
}

} // namespace

// ============================== tools ==============================

json ToolReadFile(const json& a) {
    fs::path p = ResolvePath(a.at("path").get<std::string>());
    std::error_code ec;
    if (!fs::exists(p, ec)) return ErrorResult("File does not exist: " + PathToUtf8(p));
    if (fs::is_directory(p, ec)) return ErrorResult("Path is a directory (use list_dir): " + PathToUtf8(p));

    // images are returned as images so Claude can look at them
    std::string ext = ToLowerAscii(U8(p.extension()));
    static const std::map<std::string, std::string> kImg = {
        {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".webp", "image/webp"} };
    auto img = kImg.find(ext);
    if (img != kImg.end()) {
        auto size = fs::file_size(p, ec);
        if (size > 5 * 1024 * 1024) return ErrorResult("Image is larger than 5 MB; use pull_file to copy it to the local PC instead.");
        std::string bytes, err;
        if (!ReadAllBytes(p, bytes, err)) return ErrorResult(err);
        Remember(p);
        return json{ {"image", Base64Encode(bytes)}, {"mimeType", img->second}, {"isError", false} };
    }

    std::string text, err; Enc enc;
    if (!LoadText(p, text, enc, err)) {
        if (err == "binary") return ErrorResult("File appears to be binary (" + HumanSize(fs::file_size(p, ec)) + "). Use pull_file to copy it to the local PC.");
        return ErrorResult(err);
    }
    Remember(p);
    if (text.empty()) return TextResult("<file is empty>");
    auto lines = SplitLines(text);
    long long offset = a.value("offset", 1LL); if (offset < 1) offset = 1;
    long long limit = a.value("limit", 2000LL); if (limit < 1) limit = 1;
    std::string out;
    size_t last = std::min<size_t>(lines.size(), (size_t)(offset - 1 + limit));
    for (size_t i = (size_t)offset - 1; i < last; ++i) {
        out += Numbered(i + 1, ClipLine(lines[i], 2000));
        if (out.size() > 200000) { last = i + 1; break; }
    }
    if ((size_t)offset > lines.size())
        return TextResult("<file has only " + std::to_string(lines.size()) + " lines; offset " + std::to_string(offset) + " is past the end>");
    if (last < lines.size())
        out += "\n[Showing lines " + std::to_string(offset) + "-" + std::to_string(last) + " of " + std::to_string(lines.size()) +
               ". Use offset/limit to read more.]";
    return TextResult(out);
}

json ToolWriteFile(const json& a) {
    fs::path p = ResolvePath(a.at("path").get<std::string>());
    std::string content = a.at("content").get<std::string>();
    std::string err = CheckWritable(p);
    if (!err.empty()) return ErrorResult(err);
    std::error_code ec;
    bool existed = fs::exists(p, ec);
    Enc enc = Enc::Utf8;
    if (existed) {   // keep the file's existing encoding / BOM
        std::string old; Enc e;
        if (LoadText(p, old, e, err)) enc = e;
        err.clear();
    }
    if (!SaveText(p, content, enc, err)) return ErrorResult(err);
    Remember(p);
    return TextResult((existed ? "Updated " : "Created ") + PathToUtf8(p) + " (" + HumanSize(content.size()) + ")");
}

json ToolEditFile(const json& a) {
    fs::path p = ResolvePath(a.at("path").get<std::string>());
    std::string oldS = a.at("old_string").get<std::string>();
    std::string newS = a.at("new_string").get<std::string>();
    bool all = a.value("replace_all", false);
    if (oldS.empty()) return ErrorResult("old_string must not be empty (use write_file to create files).");
    if (oldS == newS) return ErrorResult("old_string and new_string are identical.");
    std::error_code ec;
    if (!fs::exists(p, ec)) return ErrorResult("File does not exist: " + PathToUtf8(p));
    std::string err = CheckWritable(p);
    if (!err.empty()) return ErrorResult(err);

    std::string text; Enc enc;
    if (!LoadText(p, text, enc, err)) return ErrorResult(err == "binary" ? "Cannot edit a binary file." : err);

    auto count = [&](const std::string& needle) {
        size_t n = 0, pos = 0;
        while ((pos = text.find(needle, pos)) != std::string::npos) { ++n; pos += needle.size(); }
        return n;
    };
    // Claude sends \n; the file may use \r\n. Try the file's convention when the literal text is not found.
    size_t n = count(oldS);
    if (n == 0 && text.find("\r\n") != std::string::npos && oldS.find('\n') != std::string::npos) {
        auto toCrlf = [](const std::string& s) {
            std::string r; r.reserve(s.size() + 16);
            for (size_t i = 0; i < s.size(); ++i) {
                if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r')) r += '\r';
                r += s[i];
            }
            return r;
        };
        std::string o2 = toCrlf(oldS);
        size_t n2 = count(o2);
        if (n2 > 0) { oldS = o2; newS = toCrlf(newS); n = n2; }
    }
    if (n == 0) return ErrorResult("old_string was not found in " + PathToUtf8(p) + ". Re-read the file and copy the text exactly (including indentation).");
    if (n > 1 && !all) return ErrorResult("old_string occurs " + std::to_string(n) + " times. Add more surrounding context to make it unique, or set replace_all=true.");

    size_t firstPos = text.find(oldS);
    std::string result;
    result.reserve(text.size() + (newS.size() > oldS.size() ? (newS.size() - oldS.size()) * n : 0));
    size_t pos = 0, hit;
    while ((hit = text.find(oldS, pos)) != std::string::npos) {
        result.append(text, pos, hit - pos);
        result += newS;
        pos = hit + oldS.size();
        if (!all) break;
    }
    result.append(text, pos, std::string::npos);
    if (!SaveText(p, result, enc, err)) return ErrorResult(err);
    Remember(p);

    // snippet around the (first) change
    size_t lineNo = 1 + std::count(result.begin(), result.begin() + firstPos, '\n');
    size_t newLines = 1 + std::count(newS.begin(), newS.end(), '\n');
    auto lines = SplitLines(result);
    size_t from = lineNo > 4 ? lineNo - 4 : 1;
    size_t to = std::min(lines.size(), lineNo + newLines + 3);
    std::string out = "Edited " + PathToUtf8(p) + (n > 1 ? " (" + std::to_string(n) + " replacements)" : "") + ". Snippet:\n";
    for (size_t i = from; i <= to && i <= lines.size(); ++i) out += Numbered(i, ClipLine(lines[i - 1], 500));
    return TextResult(TruncateMiddle(out, 8000));
}

json ToolListDir(const json& a) {
    fs::path p = ResolvePath(a.value("path", std::string(".")));
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return ErrorResult("Not a directory: " + PathToUtf8(p));
    struct Item { bool dir; std::string name; uintmax_t size; fs::file_time_type t; };
    std::vector<Item> items;
    for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        Item i{ it->is_directory(e2), U8(it->path().filename()), 0, it->last_write_time(e2) };
        if (!i.dir) i.size = it->file_size(e2);
        items.push_back(std::move(i));
    }
    std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) {
        if (x.dir != y.dir) return x.dir;
        return ToLowerAscii(x.name) < ToLowerAscii(y.name);
    });
    std::string out = PathToUtf8(p) + "\n";
    size_t shown = 0;
    for (auto& i : items) {
        if (++shown > 1000) { out += "... " + std::to_string(items.size() - 1000) + " more entries\n"; break; }
        char sz[24]; snprintf(sz, sizeof(sz), "%10s", i.dir ? "<DIR>" : HumanSize(i.size).c_str());
        out += FormatTime(i.t) + "  " + sz + "  " + i.name + (i.dir ? std::string(1, (char)fs::path::preferred_separator) : "") + "\n";
    }
    if (items.empty()) out += "(empty directory)\n";
    return TextResult(out);
}

json ToolGlob(const json& a) {
    std::string pattern = a.at("pattern").get<std::string>();
    fs::path base = ResolvePath(a.value("path", std::string(".")));
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return ErrorResult("Not a directory: " + PathToUtf8(base));
    std::replace(pattern.begin(), pattern.end(), '\\', '/');
    Regex re; std::string err;
    if (!re.Compile(GlobToRegex(pattern), kGlobFlags, err)) return ErrorResult("Bad glob pattern: " + err);
    int maxDepth = pattern.find("**") == std::string::npos ? (int)std::count(pattern.begin(), pattern.end(), '/') : -1;

    std::vector<Found> found;
    Walk(base, maxDepth, [&](const fs::directory_entry& e, const std::string& rel) {
        if (re.Matches(rel)) { std::error_code e2; found.push_back({ e.path(), e.last_write_time(e2) }); }
        return found.size() < 100000;
    });
    std::sort(found.begin(), found.end(), [](const Found& x, const Found& y) { return x.mtime > y.mtime; });
    if (found.empty()) return TextResult("No files found");
    const size_t kLimit = 250;
    std::string out;
    for (size_t i = 0; i < found.size() && i < kLimit; ++i) out += PathToUtf8(found[i].path) + "\n";
    if (found.size() > kLimit) out += "[" + std::to_string(found.size() - kLimit) + " more results not shown; use a more specific pattern]\n";
    return TextResult(out);
}

json ToolGrep(const json& a) {
    std::string pattern = a.at("pattern").get<std::string>();
    fs::path base = ResolvePath(a.value("path", std::string(".")));
    std::string mode = a.value("output_mode", std::string("files_with_matches"));
    bool icase = a.value("case_insensitive", false);
    bool multiline = a.value("multiline", false);
    bool lineNumbers = a.value("line_numbers", true);
    int ctx = a.value("context", 0);
    int before = a.value("before", ctx), after = a.value("after", ctx);
    size_t headLimit = a.value("head_limit", 250);
    if (headLimit == 0) headLimit = SIZE_MAX;
    std::string fileGlob = a.value("glob", std::string());

    std::string err;
    Regex re;
    uint32_t flags = (icase ? PCRE2_CASELESS : 0) | (multiline ? (PCRE2_MULTILINE | PCRE2_DOTALL) : 0);
    if (!re.Compile(pattern, flags, err)) return ErrorResult(err);
    Regex globRe;
    bool globOnName = false;
    if (!fileGlob.empty()) {
        std::replace(fileGlob.begin(), fileGlob.end(), '\\', '/');
        globOnName = fileGlob.find('/') == std::string::npos;
        if (!globRe.Compile(GlobToRegex(fileGlob), kGlobFlags, err)) return ErrorResult("Bad glob: " + err);
    }

    std::error_code ec;
    std::vector<Found> files;
    bool singleFile = fs::is_regular_file(base, ec);
    if (singleFile) files.push_back({ base, fs::last_write_time(base, ec) });
    else if (fs::is_directory(base, ec)) {
        Walk(base, -1, [&](const fs::directory_entry& e, const std::string& rel) {
            if (!fileGlob.empty()) {
                std::string subject = globOnName ? U8(e.path().filename()) : rel;
                if (!globRe.Matches(subject)) return true;
            }
            std::error_code e2;
            if (e.file_size(e2) > 20 * 1024 * 1024) return true;
            files.push_back({ e.path(), e.last_write_time(e2) });
            return files.size() < 200000;
        });
    } else return ErrorResult("Path does not exist: " + PathToUtf8(base));
    std::sort(files.begin(), files.end(), [](const Found& x, const Found& y) { return x.mtime > y.mtime; });

    std::string out;
    size_t outLines = 0, matchedFiles = 0, totalMatches = 0;
    bool limited = false;
    auto emit = [&](const std::string& line) {
        if (outLines >= headLimit || out.size() > kMaxToolOutput) { limited = true; return false; }
        out += line; out += '\n'; ++outLines;
        return true;
    };

    for (auto& f : files) {
        if (limited) break;
        std::string text; Enc enc;
        if (!LoadText(f.path, text, enc, err)) continue;   // binary or unreadable
        std::string name = PathToUtf8(f.path);

        // find matching line indices (0-based)
        std::vector<size_t> lineStarts{ 0 };
        for (size_t i = 0; i < text.size(); ++i) if (text[i] == '\n') lineStarts.push_back(i + 1);
        auto lineOf = [&](size_t off) { return (size_t)(std::upper_bound(lineStarts.begin(), lineStarts.end(), off) - lineStarts.begin()) - 1; };
        std::set<size_t> hitLines;
        size_t hits = 0;
        if (multiline) {
            size_t pos = 0, b, e;
            while (pos <= text.size() && re.Find(text.data(), text.size(), pos, b, e)) {
                ++hits;
                for (size_t l = lineOf(b); l <= lineOf(e > b ? e - 1 : b); ++l) hitLines.insert(l);
                pos = e > b ? e : b + 1;
                if (mode == "files_with_matches") break;
            }
        } else {
            for (size_t l = 0; l < lineStarts.size(); ++l) {
                size_t s = lineStarts[l];
                size_t e = l + 1 < lineStarts.size() ? lineStarts[l + 1] - 1 : text.size();
                if (e > s && text[e - 1] == '\r') --e;
                size_t mb, me;
                if (re.Find(text.data() + s, e - s, 0, mb, me)) {
                    ++hits; hitLines.insert(l);
                    if (mode == "files_with_matches") break;
                }
            }
        }
        if (!hits) continue;
        ++matchedFiles; totalMatches += hits;

        if (mode == "files_with_matches") { if (!emit(name)) break; continue; }
        if (mode == "count") { if (!emit(name + ":" + std::to_string(hits))) break; continue; }

        // content mode
        auto lineText = [&](size_t l) {
            size_t s = lineStarts[l];
            size_t e = l + 1 < lineStarts.size() ? lineStarts[l + 1] - 1 : text.size();
            if (e > s && text[e - 1] == '\r') --e;
            return ClipLine(text.substr(s, e - s), 500);
        };
        std::set<size_t> show;
        for (size_t l : hitLines) {
            size_t from = l >= (size_t)before ? l - before : 0;
            for (size_t k = from; k <= l + after && k < lineStarts.size(); ++k) show.insert(k);
        }
        size_t prev = SIZE_MAX;
        std::string prefix = singleFile ? "" : name;
        for (size_t l : show) {
            if (prev != SIZE_MAX && l != prev + 1) if (!emit("--")) break;
            char sep = hitLines.count(l) ? ':' : '-';
            std::string line = prefix;
            if (!prefix.empty()) line += sep;
            if (lineNumbers) { line += std::to_string(l + 1); line += sep; }
            line += lineText(l);
            if (!emit(line)) break;
            prev = l;
        }
    }
    if (matchedFiles == 0) return TextResult("No matches found");
    if (mode == "count") out += "[" + std::to_string(totalMatches) + " matches in " + std::to_string(matchedFiles) + " files]\n";
    if (limited) out += "[Output limited; narrow the search or raise head_limit]\n";
    return TextResult(out);
}

json ToolReadChunk(const json& a) {
    fs::path p = ResolvePath(a.at("path").get<std::string>());
    uint64_t offset = a.value("offset", 0ULL);
    uint64_t length = std::min<uint64_t>(a.value("length", (uint64_t)kTransferChunk), kTransferChunk);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return ErrorResult("Not a file: " + PathToUtf8(p));
    uint64_t size = fs::file_size(p, ec);
    std::ifstream f(p, std::ios::binary);
    if (!f) return ErrorResult("Cannot open file: " + PathToUtf8(p));
    f.seekg((std::streamoff)offset);
    std::string buf((size_t)std::min<uint64_t>(length, size > offset ? size - offset : 0), '\0');
    f.read(buf.data(), (std::streamsize)buf.size());
    buf.resize((size_t)f.gcount());
    return json{ {"data", Base64Encode(buf)}, {"size", size}, {"eof", offset + buf.size() >= size}, {"isError", false},
                 {"path", PathToUtf8(p)} };
}

json ToolWriteChunk(const json& a) {
    fs::path p = ResolvePath(a.at("path").get<std::string>());
    uint64_t offset = a.value("offset", 0ULL);
    bool overwrite = a.value("overwrite", false);
    std::string data;
    if (!Base64Decode(a.at("data").get<std::string>(), data)) return ErrorResult("Invalid base64 data");
    std::error_code ec;
    if (offset == 0) {
        if (fs::exists(p, ec) && !overwrite)
            return ErrorResult("Remote file already exists: " + PathToUtf8(p) + " (pass overwrite=true to replace it)");
        if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream f(p, std::ios::binary | (offset == 0 ? std::ios::trunc : (std::ios::in | std::ios::out)));
    if (!f) return ErrorResult("Cannot open for writing: " + PathToUtf8(p));
    f.seekp((std::streamoff)offset);
    f.write(data.data(), (std::streamsize)data.size());
    f.close();
    if (!f) return ErrorResult("Write failed: " + PathToUtf8(p));
    Remember(p);
    return json{ {"text", "ok"}, {"isError", false}, {"path", PathToUtf8(p)} };
}

} // namespace rc
