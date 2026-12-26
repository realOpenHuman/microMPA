#include "files.hpp"
#include <minizip/unzip.h>
#include <expat.h>
#include <iconv.h>
#include <cerrno>
#include <array>
#include <fstream>
#include <thread>
#include <algorithm>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <signal.h>
#endif
namespace mpa {
fs::path executable;
// Only fixed binaries and internally generated ASCII arguments. Never invoke a shell.
static int runCaptured(const fs::path& program, const vector<string>& args, int seconds,
                       const string& output) {
    require(program.is_absolute(), "子进程路径必须是绝对路径");
#ifdef _WIN32
    require(output.empty(), "本机不支持旧版 DOC 解析，请另存为 DOCX");
    std::wstring cmd = L"\"" + program.wstring() + L"\"";
    for (auto& s : args) {
        require(s.find_first_of("\"\r\n\\") == string::npos, "不安全的子进程参数");
        cmd += L" \"" + std::wstring(s.begin(), s.end()) + L"\"";
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    require(CreateProcessW(program.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi),
            "无法启动子进程");
    auto job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.ProcessMemoryLimit = 128 * MiB;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 2);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job)
            CloseHandle(job);
        throw Error("无法限制子进程资源");
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, seconds * 1000) == WAIT_OBJECT_0)
        GetExitCodeProcess(pi.hProcess, &code);
    else
        TerminateProcess(pi.hProcess, 1);
    CloseHandle(job);
    CloseHandle(pi.hProcess);
    return int(code);
#else
    vector<char*> argv{const_cast<char*>(program.c_str())};
    for (auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t child = fork();
    require(child >= 0, "fork 失败");
    if (!child) {
        rlimit mem{144 * MiB, 144 * MiB}, file{512 * MiB, 512 * MiB};
        if (setrlimit(RLIMIT_AS, &mem) || setrlimit(RLIMIT_FSIZE, &file))
            _exit(127);
        if (!output.empty()) {
            int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
                _exit(127);
            if (fd != STDOUT_FILENO)
                close(fd);
        }
        execv(program.c_str(), argv.data());
        _exit(127);
    }
    for (int i = 0; i < seconds * 20; i++) {
        int status = 0;
        auto pid = waitpid(child, &status, WNOHANG);
        if (pid == child)
            return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        std::this_thread::sleep_for(50ms);
    }
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    return 1;
#endif
}
int runProcess(const fs::path& program, const vector<string>& args, int seconds) {
    return runCaptured(program, args, seconds, {});
}
namespace {
constexpr size_t block = 64 * 1024, maxFile = 512 * MiB;
struct Scratch {
    string path = "scratch/" + id();
    Scratch() {
        fs::create_directories("scratch");
    }
    ~Scratch() {
        std::error_code ec;
        fs::remove(path, ec);
    }
};
string extension(string name) {
    auto n = name.rfind('.');
    if (n == string::npos)
        return {};
    auto ext = name.substr(n);
    for (char& c : ext)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return ext;
}
struct Zip {
    unzFile z;
    explicit Zip(const string& path) : z(unzOpen64(path.c_str())) {
        require(z, "无法打开 ZIP");
    }
    Zip(const Zip&) = delete;
    ~Zip() {
        unzClose(z);
    }
    template <class Visit> void walk(Visit visit) {
        unz_global_info64 global{};
        require(unzGetGlobalInfo64(z, &global) == UNZ_OK && global.number_entry <= 20000, "ZIP 目录超限");
        std::uint64_t size = 0;
        if (global.number_entry)
            require(unzGoToFirstFile(z) == UNZ_OK, "ZIP 目录损坏");
        for (unsigned i = 0; i < global.number_entry; i++) {
            unz_file_info64 entry{};
            char name[1025]{};
            require(unzGetCurrentFileInfo64(z, &entry, name, sizeof name, nullptr, 0, nullptr, 0) ==
                            UNZ_OK &&
                        entry.size_filename <= 1024,
                    "无效 ZIP 文件名");
            require(entry.uncompressed_size <= 2048ULL * MiB - size, "ZIP 总大小超出 2 GiB");
            size += entry.uncompressed_size;
            visit(i, entry, string(name, entry.size_filename));
            if (i + 1 < global.number_entry)
                require(unzGoToNextFile(z) == UNZ_OK, "ZIP 目录损坏");
        }
    }
    template <class Consume>
    void read(const unz_file_info64& entry, Consume consume, size_t limit = maxFile) {
        require(!(entry.flag & 1) && ((entry.external_fa >> 16) & 0170000) != 0120000 &&
                    entry.uncompressed_size <= limit,
                "成员加密、链接或超限");
        require(unzOpenCurrentFile(z) == UNZ_OK, "无法读取 ZIP 成员");
        std::array<char, block> data;
        size_t total = 0;
        try {
            while (true) {
                int n = unzReadCurrentFile(z, data.data(), unsigned(data.size()));
                require(n >= 0, "解压失败");
                if (!n)
                    break;
                total += n;
                require(total <= limit, "实际解压量超限");
                consume(string_view(data.data(), n));
            }
        } catch (...) {
            unzCloseCurrentFile(z);
            throw;
        }
        require(unzCloseCurrentFile(z) == UNZ_OK && total == entry.uncompressed_size, "ZIP CRC 或长度错误");
    }
};
struct Page {
    size_t offset = 0, seen = 0, line = 1, wanted = 0;
    string query, carry, out;
    J matches = J::array();
    explicit Page(const J& r)
        : offset(r.value("offset", 0u)), wanted(r.value("line", 0u)), query(text(r, "query")) {
        require(query.size() <= 256 && offset <= maxFile, "检索条件超限");
    }
    void add(string_view s) {
        require(s.find('\0') == string_view::npos, "不是支持的文本文件");
        size_t start = seen;
        seen += s.size();
        if (!query.empty()) {
            string win = carry;
            win += s;
            auto base = start - carry.size();
            size_t pos = offset > base ? offset - base : 0;
            while (matches.size() < 30 && (pos = win.find(query, pos)) != string::npos) {
                if (pos + query.size() > carry.size())
                    matches.push_back(
                        {{"offset", base + pos}, {"snippet", win.substr(pos > 80 ? pos - 80 : 0, 350)}});
                pos += query.size();
            }
            carry = win.substr(win.size() - std::min(win.size(), query.size() - 1));
            return;
        }
        if (out.size() >= 20004)
            return;
        while (line < wanted) {
            auto p = s.find('\n');
            if (p == string_view::npos)
                return;
            line++;
            s.remove_prefix(p + 1);
            start += p + 1;
        }
        auto skip = offset > start ? offset - start : 0;
        if (skip >= s.size())
            return;
        if (out.empty())
            offset = start + skip;
        out += s.substr(skip, 20004 - out.size());
    }
    J result() {
        if (!query.empty())
            return {{"matches", matches}, {"bytes", seen}};
        auto chunk = head(out, 20000);
        return {{"text", chunk},
                {"bytes", seen},
                {"next_offset", chunk.size() < out.size() ? J(offset + chunk.size()) : J(nullptr)}};
    }
};
struct Xml {
    Page& page;
    bool bad = false;
    static void XMLCALL data(void* p, const char* s, int n) noexcept {
        auto& x = *static_cast<Xml*>(p);
        try {
            x.page.add({s, size_t(n)});
        } catch (...) {
            x.bad = true;
        }
    }
    static void XMLCALL end(void* p, const char* tag) noexcept {
        string_view t(tag);
        if (t == "w:p" || t == "a:p" || t == "row" || t == "si")
            data(p, "\n", 1);
        else if (t == "c")
            data(p, "\t", 1);
    }
    void parse(Zip& zip, const unz_file_info64& entry) {
        auto parser = XML_ParserCreate(nullptr);
        require(parser, "XML 初始化失败");
        std::unique_ptr<XML_ParserStruct, decltype(&XML_ParserFree)> guard(parser, XML_ParserFree);
        XML_SetUserData(parser, this);
        XML_SetCharacterDataHandler(parser, data);
        XML_SetEndElementHandler(parser, end);
        XML_SetStartDoctypeDeclHandler(parser, [](void* p, const char*, const char*, const char*, int) {
            static_cast<Xml*>(p)->bad = true;
        });
        zip.read(
            entry,
            [&](string_view s) {
                require(XML_Parse(parser, s.data(), int(s.size()), 0) == XML_STATUS_OK && !bad,
                        "XML 无效或包含 DTD");
            },
            32 * MiB);
        require(XML_Parse(parser, "", 0, 1) == XML_STATUS_OK && !bad, "XML 不完整");
    }
};
// The source is replayable: retry GB18030 only on invalid UTF-8. The page and
// byte offsets refer to the decoded UTF-8 stream, not the source encoding.
struct EncodingError {};
template <class Read> void readEncoded(Read read, Page& page, const J& request) {
    for (const char* enc : {"UTF-8", "GB18030"}) {
        auto codec = iconv_open("UTF-8", enc);
        require(codec != reinterpret_cast<iconv_t>(-1), "字符集不可用");
        struct End {
            iconv_t codec;
            ~End() {
                iconv_close(codec);
            }
        } end{codec};
        string pending;
        try {
            read([&](string_view part) {
                pending.append(part);
                char* src = pending.data();
                size_t left = pending.size();
                while (left) {
                    std::array<char, block> buf;
                    char* dst = buf.data();
                    size_t space = buf.size();
                    auto result = iconv(codec, &src, &left, &dst, &space);
                    int why = errno;
                    page.add({buf.data(), buf.size() - space});
                    if (result == size_t(-1)) {
                        if (why == EINVAL && left <= 4)
                            break;
                        if (why != E2BIG)
                            throw EncodingError{};
                    }
                }
                pending.erase(0, pending.size() - left);
            });
            if (!pending.empty())
                throw EncodingError{};
            return;
        } catch (const EncodingError&) {
            page = Page(request);
        }
    }
    throw Error("文件并非有效的 UTF-8 或 GB18030 文本");
}
void streamText(const string& path, Page& page, const J& request) {
    readEncoded(
        [&](auto consume) {
            std::ifstream input(path, std::ios::binary);
            require(bool(input), "文件不可用");
            std::array<char, block> buf;
            while (input) {
                input.read(buf.data(), buf.size());
                consume(string_view(buf.data(), size_t(input.gcount())));
            }
            require(input.eof(), "读取失败");
        },
        page, request);
}
J inspectPath(const string& path, const string& suffix, const vector<int>& indices, size_t depth,
              const J& request) {
    require(fs::file_size(path) <= maxFile, "文件超过 512 MiB");
    Page page(request);
    if (suffix == ".zip") {
        Zip zip(path);
        J list = J::array();
        size_t count = 0;
        Scratch temp;
        string sub;
        bool selected = false;
        zip.walk([&](unsigned i, const unz_file_info64& entry, const string& name) {
            count++;
            if (depth == indices.size()) {
                if (i >= page.offset && list.size() < 60)
                    list.push_back({i, head(name, 200), entry.uncompressed_size});
                return;
            }
            if (int(i) != indices[depth])
                return;
            selected = true;
            sub = extension(name);
            if (sub != ".zip" && sub != ".doc" && sub != ".docx" && sub != ".xlsx" && sub != ".pptx" &&
                sub != ".pdf" && sub != ".png" && sub != ".jpg" && sub != ".jpeg") {
                require(depth + 1 == indices.size(), "成员不是 ZIP");
                readEncoded([&](auto consume) { zip.read(entry, consume); }, page, request);
                sub.clear();
                return;
            }
            require(fs::space("scratch").available > 1024 * MiB + entry.uncompressed_size, "可用空间不足");
            std::ofstream out(temp.path, std::ios::binary);
            out.exceptions(std::ios::failbit | std::ios::badbit);
            zip.read(entry, [&](auto b) { out.write(b.data(), b.size()); });
            out.close();
        });
        if (depth == indices.size())
            return {{"count", count}, {"entries", list}};
        require(selected, "无效的成员索引");
        if (sub.empty())
            return page.result();
        require(depth < 3 || sub != ".zip", "嵌套层数超过 3");
        return inspectPath(temp.path, sub, indices, depth + 1, request);
    }
    require(depth == indices.size(), "非 ZIP 文件不接受成员索引");
    if (suffix == ".docx" || suffix == ".xlsx" || suffix == ".pptx") {
        Zip doc(path);
        Xml xml{page};
        size_t total = 0;
        doc.walk([&](unsigned, const unz_file_info64& e, const string& name) {
            if (name == "word/document.xml" || name == "xl/sharedStrings.xml" ||
                name.starts_with("xl/worksheets/sheet") || name.starts_with("ppt/slides/slide")) {
                total += e.uncompressed_size;
                require(total <= 64 * MiB, "Office 文本超限");
                page.add("\n[" + name + "]\n");
                xml.parse(doc, e);
            }
        });
        require(total > 0, "没有可解析的 Office 文本");
    } else if (suffix == ".doc") {
        std::ifstream raw(path, std::ios::binary);
        char sig[8]{};
        raw.read(sig, sizeof sig);
        const string_view magic(sig, size_t(raw.gcount()));
        if (magic.starts_with("PK\x03\x04"))
            return inspectPath(path, ".docx", indices, depth, request);
        if (magic.starts_with("\xd0\xcf\x11\xe0")) {
            const char* exe = std::getenv("MPA_ANTIWORD");
            require(exe && *exe, "旧版 DOC 解析器不可用，请另存为 DOCX");
            Scratch doc;
            require(runCaptured(fs::path(reinterpret_cast<const char8_t*>(exe)),
                                {"-m", "UTF-8.txt", "-w", "0", path}, 16, doc.path) == 0 &&
                        fs::file_size(doc.path) > 0,
                    "旧版 Word 文件无法提取文字，请另存为 DOCX");
            streamText(doc.path, page, request);
        } else {
            require(!magic.starts_with("{\\rtf"), "此 DOC 是 RTF 格式，请另存为 DOCX");
            streamText(path, page, request);
        }
    } else if (suffix == ".pdf") {
        const char* tool = std::getenv("MPA_PDFTOTEXT");
        require(tool && *tool, "需要通过 MPA_PDFTOTEXT 指定 pdftotext 可执行文件绝对路径");
        Scratch pdf;
        require(runProcess(fs::path(reinterpret_cast<const char8_t*>(tool)),
                           {"-enc", "UTF-8", "-l", "100", path, pdf.path}, 16) == 0,
                "PDF 解析失败");
        streamText(pdf.path, page, request);
    } else if (suffix == ".png" || suffix == ".jpg" || suffix == ".jpeg")
        return {{"image", contentImage(path)}};
    else
        streamText(path, page, request);
    return page.result();
}
} // namespace
string contentImage(const string& path) {
    require(fs::file_size(path) <= 3 * MiB, "图片超过 3 MiB，请压缩后重发");
    std::ifstream f(path, std::ios::binary);
    string bytes((std::istreambuf_iterator<char>(f)), {});
    string type = bytes.starts_with("\x89PNG\r\n\x1a\n") ? "png"
                  : bytes.starts_with("\xff\xd8\xff")    ? "jpeg"
                                                         : "";
    require(!type.empty(), "仅支持 PNG/JPEG");
    return "data:image/" + type + ";base64," + base64(bytes);
}
J inspect(const J& r) {
    auto handle = text(r, "handle");
    require(handle.size() == 22 &&
                handle.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == string::npos,
            "附件 ID 无效");
    string path = "media/" + handle;
    require(!fs::is_symlink(path) && fs::is_regular_file(path), "附件不存在");
    auto indices = r.value("indices", vector<int>{});
    require(indices.size() <= 4, "嵌套过深");
    return inspectPath(path, extension(text(r, "name")), indices, 0, r);
}
J fileWorker(const J& request) {
    Scratch in, out;
    {
        std::ofstream stream(in.path, std::ios::binary);
        stream << dump(request);
        require(bool(stream), "不能创建解析请求");
    }
    require(runProcess(executable, {"--worker", in.path, out.path}, 24) == 0 && fs::exists(out.path) &&
                fs::file_size(out.path) < 5 * MiB,
            "附件解析进程超时或失败");
    auto r = J::parse(std::ifstream(out.path, std::ios::binary));
    return r;
}
} // namespace mpa
