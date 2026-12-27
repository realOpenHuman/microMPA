#include "agent.hpp"
#include "soul.hpp"
#include "files.hpp"
#include <csignal>
#include <fstream>
#include <iostream>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif
using namespace mpa;
namespace {
const char* help = R"(microMPA 0.1 — C++20 单用户助手
用法: mpa [--data 数据目录] 命令 [参数]
  doctor                         检查本机与登录状态，不联网
  login-codex                    独立授权 Codex
  set-deepseek                   本地输入搜索 API Key，不回显
  usage                          每日各模型调用次数、输入和输出 Token
  login-weixin                   独立扫码绑定微信，仅接收扫码账号私聊
  chat "消息"                    仅终端对话；会调用 Codex
  run                            启动微信、提醒与记忆服务
  remind "2026-12-31 12:00:00" "内容" [daily|weekly]
  jobs | deliveries              查看提醒或投递状态，时间为 UTC+8
  dream | memory                 整理人格与记忆或查看长期记忆
  soul | soul-history            查看当前人格或变更记录
  soul-learn                     只提炼新增对话中的人格倾向
  soul-restore 版本号            恢复某版人格，保留变更历史（0 为初始状态）
  approvals | approve ID | reject ID    独立审批，仅限授权的 Linux 服务
  inspect 文件路径 [成员编号 ...]   离线解析，成员编号从 0 开始
默认目录: 用户主目录/.microMPA，使用独立 --data 隔离不同项目。
可选环境变量: DEEPSEEK_API_KEY、MPA_PDFTOTEXT、MPA_ALLOWED_UNITS。
网页选项: MPA_DEEPSEEK_FETCH、MPA_WEB_FAKE_IP，默认关闭，启用条件见 README。
)";
class Lease {
#ifdef _WIN32
    HANDLE fd = INVALID_HANDLE_VALUE;

  public:
    Lease() {
        fd = CreateFileW(L"agent.lock", GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, 0, nullptr);
        require(fd != INVALID_HANDLE_VALUE, "此数据目录已有进程运行");
    }
    ~Lease() {
        CloseHandle(fd);
    }
#else
    int fd = -1;

  public:
    Lease() {
        fd = open("agent.lock", O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        require(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0, "此数据目录已有进程运行");
    }
    ~Lease() {
        close(fd);
    }
#endif
};
void printRows(const Rows& rows) {
    for (auto& row : rows) {
        for (auto& v : row)
            std::cout << dump(v) << ' ';
        std::cout << '\n';
    }
    if (rows.empty())
        std::cout << "(无记录)\n";
}
fs::path binary() {
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    auto n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    require(n && n < path.size(), "无法定位程序");
    path.resize(n);
    return path;
#else
    return fs::read_symlink("/proc/self/exe");
#endif
}
int execute(vector<string> args) {
    executable = binary();
    if (args.size() == 3 && args[0] == "--worker") {
        for (int i = 1; i <= 2; i++)
            require(args[i].starts_with("scratch/") && args[i].size() == 30 &&
                        args[i].find_first_not_of(
                            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", 8) ==
                            string::npos,
                    "非法临时路径");
        J result;
        try {
            result = inspect(J::parse(std::ifstream(args[1], std::ios::binary)));
        } catch (const Error& e) {
            result = {{"error", e.what()}};
        } catch (...) {
            result = {{"error", "无法解析文件"}};
        }
        std::ofstream out(args[2], std::ios::binary);
        out << dump(result);
        out.close();
        return out ? 0 : 1;
    }
    fs::path root;
    if (args.size() >= 2 && args[0] == "--data") {
        root = fs::absolute(fs::path(std::u8string(reinterpret_cast<const char8_t*>(args[1].c_str()))));
        args.erase(args.begin(), args.begin() + 2);
    }
    if (args.empty() || args[0] == "help" || args[0] == "--help") {
        std::cout << help;
        return 0;
    }
    auto cmd = args.front();
    if (root.empty()) {
#ifdef _WIN32
        auto home = _wgetenv(L"USERPROFILE");
#else
        auto home = std::getenv("HOME");
#endif
        require(home, "找不到主目录");
        root = fs::path(home) / ".microMPA";
    }
    fs::path source;
    if (cmd == "inspect" && args.size() > 1)
        source = fs::absolute(fs::path(std::u8string(reinterpret_cast<const char8_t*>(args[1].c_str()))));
    fs::create_directories(root);
    fs::current_path(root);
    if (cmd == "inspect") {
        require(!source.empty() && fs::is_regular_file(source) && fs::file_size(source) <= 512 * MiB,
                "需要一个不超过 512 MiB 的文件");
        fs::create_directories("media");
        auto handle = id();
        auto path = fs::path("media") / handle;
        struct Temp {
            fs::path path;
            ~Temp() {
                std::error_code ec;
                fs::remove(path, ec);
            }
        } temp{path};
        fs::copy_file(source, path);
        vector<int> indices;
        for (size_t i = 2; i < args.size(); ++i)
            indices.push_back(std::stoi(args[i]));
        J r = fileWorker({{"handle", handle}, {"name", args[1]}, {"indices", indices}});
        if (r.contains("image"))
            r = {{"image", "图片已识别"}};
        std::cout << dump(r) << '\n';
        return r.contains("error") ? 1 : 0;
    }
    std::optional<Lease> lease;
    if (cmd == "run" || cmd == "chat" || cmd.starts_with("login-") || cmd == "dream" ||
        cmd == "soul-learn" || cmd == "soul-restore")
        lease.emplace();
    Store db("agent.db");
    Weixin wx(db);
    Codex codex(db);
    Model generate = [&](auto& model, auto& sys, auto& input, auto& tools) {
        return codex.generate(model, sys, input, tools);
    };
    Agent agent(db, wx, generate);
    if (cmd == "doctor") {
        auto info = systemStatus();
        info.update(
            J{{"auth_codex", !db.get("codex").empty()},
              {"auth_weixin", !db.get("wx_token").empty()},
              {"weixin_context", !db.get("context").empty()},
              {"router", agent.smartRoutingEnabled() ? "cloud-auto" : astra},
              {"provider", "codex"},
#ifdef MPA_ENABLE_SHELL
              {"linux_shell", true},
#else
              {"linux_shell", false},
#endif
              {"models", {luna, astra}},
              {"deepseek_key", !db.get("deepseek").empty() || std::getenv("DEEPSEEK_API_KEY") != nullptr}});
        std::cout << dump(info) << '\n';
    } else if (cmd == "login-weixin")
        wx.login();
    else if (cmd == "login-codex")
        codex.login();
    else if (cmd == "set-deepseek") {
        std::cout << "输入 DeepSeek API Key（不回显）：" << std::flush;
        auto key = readHiddenLine();
        checkHeader(key);
        require(key.starts_with("sk-") && key.size() > 12 && key.size() < 256, "密钥格式错误");
        db.saveSecret("deepseek", key);
        log("密钥已在本机保存，未向 API 发起请求");
    } else if (cmd == "usage")
        printRows(
            db.sql("SELECT day,model,calls,input,output FROM usage ORDER BY day DESC,model LIMIT 60"));
    else if (cmd == "run")
        run(db, wx, agent);
    else if (cmd == "chat" && args.size() == 2) {
        auto key = id();
        auto reply = agent.answer(key, args[1]);
        db.sql("INSERT INTO turns(request,question,answer,at) VALUES(?,?,?,?)",
               {key, args[1], reply, std::to_string(now())});
        std::cout << reply << '\n';
    } else if (cmd == "dream")
        std::cout << (agent.dream() ? "记忆已更新" : "没有待整理记录") << '\n';
    else if (cmd == "soul")
        std::cout << Soul(db).describe();
    else if (cmd == "soul-history")
        printRows(db.sql("SELECT id,datetime(at,'unixepoch','+8 hours'),kind,traits,evidence FROM "
                         "soul_versions ORDER BY id DESC LIMIT 20"));
    else if (cmd == "soul-learn")
        std::cout << (Soul(db).learn(generate) ? "已更新人格" : "没有需要更新的人格倾向") << '\n';
    else if (cmd == "soul-restore" && args.size() == 2) {
        Soul(db).restore(args[1]);
        std::cout << Soul(db).describe();
    } else if (cmd == "memory")
        std::cout << db.get("memory") << '\n';
    else if (cmd == "remind" && (args.size() == 3 || args.size() == 4)) {
        int period = args.size() == 3 ? 0 : args[3] == "daily" ? 86400 : args[3] == "weekly" ? 604800 : -1;
        auto due = parseTime(args[1]);
        require(due > now(), "提醒时间已过");
        auto key = id();
        db.schedule(key, args[2], due, period);
        std::cout << "已登记 " << key << "。需保持 run 运行，并有有效微信会话。\n";
    } else if (cmd == "jobs")
        printRows(db.sql("SELECT id,datetime(due,'unixepoch','+8 hours'),body,period,enabled FROM jobs "
                         "ORDER BY due LIMIT 100"));
    else if (cmd == "deliveries")
        printRows(db.sql("SELECT datetime(updated,'unixepoch','+8 hours'),id,state,reason,attempts FROM "
                         "outbox ORDER BY updated DESC LIMIT 40"));
    else if (cmd == "approvals")
        printRows(db.sql("SELECT id,unit,action,datetime(expires,'unixepoch','+8 hours'),state FROM "
                         "approvals ORDER BY rowid DESC LIMIT 20"));
    else if ((cmd == "approve" || cmd == "reject") && args.size() == 2)
        approve(db, args[1], cmd == "approve");
    else
        throw Error("命令或参数无效，运行 mpa help 查看用法");
    return 0;
}
int entry(vector<string> args) {
    std::signal(SIGINT, [](int) { stopping = true; });
    std::signal(SIGTERM, [](int) { stopping = true; });
    try {
        return execute(std::move(args));
    } catch (const Error& e) {
        std::cerr << e.what() << '\n';
    } catch (const std::exception&) {
        std::cerr << "本地文件、输入参数或协议数据异常。\n";
    }
    return 1;
}
} // namespace
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    vector<string> args;
    for (int i = 1; i < argc; i++) {
        auto u = fs::path(argv[i]).u8string();
        args.emplace_back(reinterpret_cast<const char*>(u.data()), u.size());
    }
    return entry(std::move(args));
}
#else
int main(int argc, char** argv) {
    umask(0077);
    return entry(vector<string>(argv + 1, argv + argc));
}
#endif
