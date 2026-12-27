#include "base.hpp"
#include "model_transport.hpp"
#include <curl/curl.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <qrcodegen.hpp>
#include <algorithm>
#include <charconv>
#include <ctime>
#include <cstdlib>
#include <iostream>
#include <iomanip>
#include <sstream>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#else
#include <netinet/in.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace mpa {
void require(bool ok, const string& why) {
    if (!ok)
        throw Error(why);
}
Time now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
string localTime(Time utc) {
    std::time_t value = utc + 8 * 3600;
    std::tm t{};
#ifdef _WIN32
    gmtime_s(&t, &value);
#else
    gmtime_r(&value, &t);
#endif
    char s[32]{};
    std::strftime(s, sizeof s, "%Y-%m-%d %H:%M:%S", &t);
    return s;
}
Time parseTime(const string& s) {
    using namespace std::chrono;
    std::tm t{};
    std::istringstream input(s);
    input >> std::get_time(&t, "%Y-%m-%d %H:%M:%S");
    year_month_day date{year(t.tm_year + 1900), month(t.tm_mon + 1), day(t.tm_mday)};
    require(!input.fail() && date.ok() && t.tm_year >= 100 && t.tm_year < 200,
            "日期无效，使用北京时间 YYYY-MM-DD HH:MM:SS");
    Time utc = duration_cast<seconds>(sys_days(date).time_since_epoch()).count() + (t.tm_hour - 8) * 3600 +
               t.tm_min * 60 + t.tm_sec;
    require(localTime(utc) == s, "日期格式错误");
    return utc;
}
void log(const string& msg) {
    static std::mutex lock;
    std::lock_guard g(lock);
    std::cerr << localTime(now()) << " " << msg << '\n';
}
string head(string_view s, size_t n) {
    if (n >= s.size())
        return string(s);
    while (n && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80)
        --n;
    return string(s.substr(0, n));
}
string text(const J& j, const char* k, string fallback) {
    auto i = j.find(k);
    if (i == j.end())
        return fallback;
    if (i->is_string())
        return i->get<string>();
    return i->is_number_integer() ? i->dump() : fallback;
}
string dump(const J& j) {
    return j.dump(-1, ' ', false, J::error_handler_t::replace);
}
string randomBytes(size_t n) {
    string b(n, '\0');
    require(RAND_bytes(reinterpret_cast<unsigned char*>(b.data()), int(n)) == 1, "随机数不可用");
    return b;
}
string base64(string_view b) {
    string s(4 * ((b.size() + 2) / 3) + 1, '\0');
    int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(s.data()),
                            reinterpret_cast<const unsigned char*>(b.data()), int(b.size()));
    require(n >= 0, "Base64 编码失败");
    s.resize(n);
    return s;
}
string url64(string_view bytes) {
    auto s = base64(bytes);
    std::replace(s.begin(), s.end(), '+', '-');
    std::replace(s.begin(), s.end(), '/', '_');
    while (s.ends_with('='))
        s.pop_back();
    return s;
}
string id() {
    return url64(randomBytes(16));
}
string decode64(string s) {
    std::replace(s.begin(), s.end(), '-', '+');
    std::replace(s.begin(), s.end(), '_', '/');
    while (s.size() % 4)
        s += '=';
    string out(s.size() + 1, '\0');
    int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                            reinterpret_cast<const unsigned char*>(s.data()), int(s.size()));
    if (s.ends_with('='))
        --n;
    if (s.ends_with("=="))
        --n;
    require(n >= 0, "Base64 格式错误");
    out.resize(n);
    return out;
}
string sha256(string_view b) {
    string h(32, '\0');
    require(EVP_Digest(b.data(), b.size(), reinterpret_cast<unsigned char*>(h.data()), nullptr,
                       EVP_sha256(), nullptr) == 1,
            "SHA-256 不可用");
    return h;
}
string quote(string_view s) {
    static const char* hex = "0123456789ABCDEF";
    string r;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
            c == '-' || c == '.' || c == '~')
            r += c;
        else {
            r += '%';
            r += hex[c >> 4];
            r += hex[c & 15];
        }
    }
    return r;
}
string unquote(string_view s) {
    string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '%') {
            out += s[i] == '+' ? ' ' : s[i];
            continue;
        }
        require(i + 2 < s.size(), "URL 编码错误");
        unsigned v = 0;
        auto r = std::from_chars(s.data() + i + 1, s.data() + i + 3, v, 16);
        require(r.ptr == s.data() + i + 3, "URL 编码错误");
        out += char(v);
        i += 2;
    }
    return out;
}
#ifdef _WIN32
static string protect(string_view s, bool encrypt) {
    DATA_BLOB in{DWORD(s.size()), reinterpret_cast<BYTE*>(const_cast<char*>(s.data()))}, out{};
    BOOL ok =
        encrypt
            ? CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)
            : CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    require(ok, "Windows 用户凭据保护失败");
    string val(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return val;
}
string seal(string_view s) {
    return base64(protect(s, true));
}
string unseal(string_view s) {
    return protect(decode64(string(s)), false);
}
#else
// POSIX storage is private to the account (0700 directory, umask 077).
string seal(string_view s) {
    return string(s);
}
string unseal(string_view s) {
    return string(s);
}
#endif
string readHiddenLine() {
#ifdef _WIN32
    auto handle = GetStdHandle(STD_INPUT_HANDLE);
    DWORD original = 0;
    require(GetConsoleMode(handle, &original) && SetConsoleMode(handle, original & ~ENABLE_ECHO_INPUT),
            "请在本机交互式终端输入");
    struct Restore {
        HANDLE h;
        DWORD mode;
        ~Restore() {
            SetConsoleMode(h, mode);
        }
    } restore{handle, original};
#else
    termios original{};
    require(tcgetattr(STDIN_FILENO, &original) == 0, "请在本机交互式终端输入");
    auto hidden = original;
    hidden.c_lflag &= ~ECHO;
    require(tcsetattr(STDIN_FILENO, TCSANOW, &hidden) == 0, "无法禁用终端回显");
    struct Restore {
        termios mode;
        ~Restore() {
            tcsetattr(STDIN_FILENO, TCSANOW, &mode);
        }
    } restore{original};
#endif
    string input;
    std::getline(std::cin, input);
    std::cout << '\n';
    return input;
}
void printQR(const string& s) {
    using Q = qrcodegen::QrCode;
    auto code = Q::encodeText(s.c_str(), Q::Ecc::MEDIUM);
    for (int y = -4; y < code.getSize() + 4; y += 2) {
        for (int x = -4; x < code.getSize() + 4; ++x) {
            bool a = code.getModule(x, y), b = code.getModule(x, y + 1);
            std::cout << (a ? (b ? " " : "▄") : (b ? "▀" : "█"));
        }
        std::cout << '\n';
    }
    std::cout << std::flush;
}
void checkHeader(string_view v) {
    require(!v.empty() && v.find_first_of("\r\n\0", 0, 3) == string_view::npos, "无效请求头");
}
namespace {
// libcurl calls this for every resolved address, including retries. Checking here avoids
// resolving a hostname once for validation and again (possibly differently) for connect.
bool publicAddress(const curl_sockaddr& addr) {
    if (addr.family == AF_INET) {
        auto ip = ntohl(reinterpret_cast<const sockaddr_in*>(&addr.addr)->sin_addr.s_addr);
        auto a = ip >> 24, b = (ip >> 16) & 255;
        // Some trusted TUN resolvers synthesize 198.18.0.0/15. Never infer this from DNS alone.
        if (a == 198 && (b == 18 || b == 19)) {
            auto* enabled = std::getenv("MPA_WEB_FAKE_IP");
            return enabled && string_view(enabled) == "1";
        }
        auto net = ip >> 8;
        return a && a != 10 && a != 127 && a < 224 && !(a == 100 && b >= 64 && b <= 127) &&
               !(a == 169 && b == 254) && !(a == 172 && b >= 16 && b <= 31) && !(a == 192 && b == 168) &&
               net != 0xc00000 && net != 0xc00002 && net != 0xc05863 && net != 0xc63364 && net != 0xcb0071;
    }
    if (addr.family != AF_INET6)
        return false;
    auto* p = reinterpret_cast<const sockaddr_in6*>(&addr.addr)->sin6_addr.s6_addr;
    return (p[0] & 0xe0) == 0x20 && !(p[0] == 0x20 && p[1] == 2) &&
           !(p[0] == 0x20 && p[1] == 1 && (p[2] < 2 || (p[2] == 13 && p[3] == 184))) &&
           !(p[0] == 0x3f && p[1] == 0xff);
}
curl_socket_t publicSocket(void*, curlsocktype purpose, curl_sockaddr* addr) {
    if (purpose != CURLSOCKTYPE_IPCXN || !publicAddress(*addr))
        return CURL_SOCKET_BAD;
    return socket(addr->family, addr->socktype, addr->protocol);
}
struct Transfer {
    const Request& request;
    string body{};
    size_t bytes = 0;
    std::exception_ptr error{};
};
size_t receive(char* p, size_t a, size_t b, void* ctx) noexcept {
    auto& t = *static_cast<Transfer*>(ctx);
    const size_t n = a * b;
    try {
        require(n <= t.request.limit - t.bytes, "响应超过限制");
        t.bytes += n;
        if (t.request.sink)
            t.request.sink({p, n});
        else
            t.body.append(p, n);
        return n;
    } catch (...) {
        t.error = std::current_exception();
        return 0;
    }
}
int cancel(void* ctx, curl_off_t, curl_off_t down, curl_off_t, curl_off_t up) {
    return stopping.load() || (ctx && static_cast<ModelProgress*>(ctx)->expired(
        down, up, ModelProgress::Clock::now()));
}
} // namespace
Response http(const Request& req) {
    static const auto init = curl_global_init(CURL_GLOBAL_DEFAULT);
    require(init == CURLE_OK, "curl 初始化失败");
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    auto* c = handle.get();
    require(c, "curl 不可用");
    Transfer t{req};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    for (auto& h : req.headers) {
        checkHeader(h);
        auto* next = curl_slist_append(headers.get(), h.c_str());
        require(next, "请求头内存不足");
        headers.release();
        headers.reset(next);
    }
    require(req.url.starts_with("https://") && req.url.find('\0') == string::npos, "仅允许 HTTPS");
    curl_easy_setopt(c, CURLOPT_URL, req.url.c_str());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(c, CURLOPT_USERAGENT, "microMPA/0.1");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, req.timeout);
    if (req.publicWeb) {
        require(curl_easy_setopt(c, CURLOPT_PROXY, "") == CURLE_OK &&
                    curl_easy_setopt(c, CURLOPT_OPENSOCKETFUNCTION, publicSocket) == CURLE_OK,
                "无法限制公网连接");
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 5L);
    }
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &t);
    ModelProgress progress;
    const bool model = req.url == modelEndpoint;
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, model ? static_cast<void*>(&progress) : nullptr);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancel);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
#ifdef _WIN32
    curl_easy_setopt(c, CURLOPT_SSL_OPTIONS, long(CURLSSLOPT_NATIVE_CA));
#endif
    if (!req.body.empty()) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, req.body.data());
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, long(req.body.size()));
    }
    auto status = curl_easy_perform(c);
    if (req.url.starts_with("https://novac2c.cdn.weixin.qq.com/c2c/upload?")) {
        curl_off_t sent = 0, elapsed = 0;
        curl_easy_getinfo(c, CURLINFO_SIZE_UPLOAD_T, &sent);
        curl_easy_getinfo(c, CURLINFO_TOTAL_TIME_T, &elapsed);
        log("backup CDN bytes=" + std::to_string(sent) + "/" + std::to_string(req.body.size()) +
            " elapsed_ms=" + std::to_string(elapsed / 1000) + " curl=" + std::to_string(status));
    }
    if (model) {
        curl_off_t elapsed = 0, first = 0;
        long requestBytes = 0, httpCode = 0;
        curl_easy_getinfo(c, CURLINFO_TOTAL_TIME_T, &elapsed);
        curl_easy_getinfo(c, CURLINFO_STARTTRANSFER_TIME_T, &first);
        curl_easy_getinfo(c, CURLINFO_REQUEST_SIZE, &requestBytes);
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &httpCode);
        log("model elapsed_ms=" + std::to_string(elapsed / 1000) +
            " first_ms=" + std::to_string(first / 1000) + " received=" + std::to_string(t.bytes) +
            " http=" + std::to_string(httpCode) + " curl=" + std::to_string(status) +
            (progress.idle ? " idle_timeout" : ""));
        if (progress.idle)
            throw TransportError("模型请求连续 180 秒无传输进展");
        if (!requestBytes && !t.bytes && (status == CURLE_COULDNT_CONNECT ||
                                         status == CURLE_COULDNT_RESOLVE_HOST))
            throw ModelConnectError(string("HTTPS: ") + curl_easy_strerror(status));
        if (status == CURLE_OPERATION_TIMEDOUT && elapsed >= 599000000)
            throw TransportError("模型请求达到 600 秒总时限");
    }
    if (t.error)
        std::rethrow_exception(t.error);
    if (status != CURLE_OK)
        throw TransportError(string("HTTPS: ") + curl_easy_strerror(status));
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_header* header = nullptr;
    string param;
    if (curl_easy_header(c, "x-encrypted-param", 0, CURLH_HEADER, -1, &header) == CURLHE_OK && header &&
        header->value)
        param = header->value;
    char *redirect = nullptr, *type = nullptr;
    curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &redirect);
    curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &type);
    return {code, std::move(t.body), std::move(param), redirect ? redirect : "", type ? type : ""};
}
J checkedJson(const Response& r) {
    require(r.status == 200, "HTTP " + std::to_string(r.status));
    auto val = J::parse(r.body, nullptr, false);
    require(val.is_object(), "远端 JSON 响应无效");
    return val;
}
} // namespace mpa
