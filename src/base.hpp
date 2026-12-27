#pragma once
#include <json.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mpa {
using std::string;
using std::string_view;
using std::vector;
using J = nlohmann::json;
using Time = std::int64_t;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
inline constexpr size_t MiB = 1024 * 1024;
inline std::atomic_bool stopping{false};
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct TransportError : Error {
    using Error::Error;
};
void require(bool ok, const string& why);
Time now();
string localTime(Time utc);
Time parseTime(const string& beijing);
string head(string_view text, size_t bytes);
string text(const J& j, const char* key, string fallback = {});
string dump(const J& j);
string randomBytes(size_t n);
string id();
string base64(string_view bytes);
string decode64(string s);
string url64(string_view bytes);
string sha256(string_view bytes);
string quote(string_view input);
string unquote(string_view input);
string seal(string_view value);
string unseal(string_view value);
void log(const string& msg);
void printQR(const string& content);
string readHiddenLine();

struct Request {
    string url;
    string body{}; // Empty body denotes GET.
    vector<string> headers{};
    long timeout = 45;
    size_t limit = 4 * MiB;
    std::function<void(string_view)> sink{};
    bool publicWeb = false; // Check the actual destination before opening each socket.
};
struct Response {
    long status;
    string body;
    string cdnParam{};
    string redirect{}, contentType{};
};
using Http = std::function<Response(const Request&)>;
Response http(const Request& request);
J checkedJson(const Response& response);
void checkHeader(string_view value);
} // namespace mpa
