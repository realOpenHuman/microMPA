#include "latex.hpp"
#include <cctype>
#ifdef __linux__
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

namespace mpa {
namespace {
string_view trimMath(string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == s.npos) return {};
    return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}

string_view formulaBody(string_view source) {
    if (source.starts_with("```")) {
        auto line = source.find('\n');
        if (line == source.npos || source.size() < line + 4 || !source.ends_with("```")) return {};
        source = source.substr(line + 1, source.size() - line - 4);
        source = trimMath(source);
    }
    if (source.size() >= 4 && ((source.starts_with("$$") && source.ends_with("$$")) ||
                               (source.starts_with("\\[") && source.ends_with("\\]")) ||
                               (source.starts_with("\\(") && source.ends_with("\\)"))))
        return trimMath(source.substr(2, source.size() - 4));
    if (source.size() >= 2 && source.starts_with('$') && source.ends_with('$'))
        return trimMath(source.substr(1, source.size() - 2));
    return trimMath(source);
}

// latex2png accepts full, trusted documents. Only pass a math subset from model output.
bool mathOnly(string_view s) {
    constexpr string_view commands =
        " frac dfrac tfrac sqrt binom dbinom tbinom cfrac overline underline bar hat widehat tilde "
        "widetilde vec dot ddot dots cdots ldots vdots ddots overbrace underbrace overset underset "
        "left right big Big bigg Bigg bigl bigr Bigl Bigr langle rangle lvert rvert vert Vert lVert rVert "
        "lceil rceil lfloor rfloor sum prod coprod int iint iiint oint limits nolimits lim limsup liminf "
        "sin cos tan cot sec csc arcsin arccos arctan sinh cosh tanh log ln exp max min sup inf det gcd "
        "arg dim mod bmod pmod operatorname text textrm mathrm mathbf mathit mathsf mathcal mathbb "
        "mathfrak boldsymbol boxed displaystyle textstyle scriptstyle quad qquad hspace thinspace "
        "alpha beta gamma delta epsilon varepsilon zeta eta theta vartheta iota kappa lambda mu nu xi "
        "pi varpi rho varrho sigma varsigma tau upsilon phi varphi chi psi omega Gamma Delta Theta "
        "Lambda Xi Pi Sigma Upsilon Phi Psi Omega partial nabla infty ell hbar Re Im forall exists "
        "nexists emptyset varnothing in notin ni subset subseteq supset supseteq cup cap bigcup bigcap "
        "land lor neg wedge vee setminus times div cdot circ ast pm mp oplus otimes perp parallel "
        "le leq ge geq neq ne approx equiv sim simeq cong propto ll gg to mapsto rightarrow leftarrow "
        "leftrightarrow Rightarrow Leftarrow Leftrightarrow implies iff longrightarrow angle degree "
        "begin end ";
    if (s.find_first_not_of(" \t\r\n") == s.npos || s.find("^^") != s.npos) return false;
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '%' || s[i] == '#' || s[i] == '$' || s[i] == '\0') return false;
        if (s[i++] != '\\') continue;
        size_t start = i;
        while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i]))) ++i;
        if (start == i) {
            if (i == s.size() || string_view("\\{} ,;:!|_&%#$").find(s[i++]) == s.npos) return false;
            continue;
        }
        auto cmd = s.substr(start, i - start);
        if (commands.find(" " + string(cmd) + " ") == commands.npos) return false;
        if (cmd == "begin" || cmd == "end") {
            constexpr string_view envs = " {aligned} {gathered} {cases} {matrix} {pmatrix} {bmatrix} {vmatrix} {Vmatrix} {array} ";
            auto end = s.find('}', i);
            if (end == s.npos || envs.find(" " + string(s.substr(i, end - i + 1)) + " ") == envs.npos)
                return false;
            i = end + 1;
        }
    }
    return true;
}

vector<ReplyPart> parseReply(string_view answer, size_t limit) {
    vector<ReplyPart> parts;
    auto plain = [&](string_view s) {
        if (s.find_first_not_of(" \t\r\n") == s.npos) return;
        while (!s.empty() && parts.size() < limit) {
            parts.push_back({head(s, 3000), false});
            s.remove_prefix(parts.back().body.size());
        }
        if (!s.empty()) parts.back().body += "\n[过长，已截断]";
    };
    size_t first = 0;
    for (size_t i = 0; i < answer.size() && parts.size() < limit;) {
        auto tail = answer.substr(i);
        string_view open, close;
        if (tail.starts_with("```latex\n") || tail.starts_with("```tex\n")) {
            open = tail.substr(0, tail.find('\n') + 1);
            close = "```";
        } else if (tail.starts_with('`')) {
            auto ticks = tail.substr(0, tail.find_first_not_of('`'));
            auto end = tail.find(ticks, ticks.size());
            if (end == tail.npos) break;
            i += end + ticks.size();
            continue;
        } else if (tail.starts_with("\\[")) {
            open = "\\["; close = "\\]";
        } else if (tail.starts_with("\\(")) {
            open = "\\("; close = "\\)";
        } else if (tail.starts_with('$')) {
            open = close = tail.starts_with("$$") ? "$$" : "$";
        } else {
            i += tail.starts_with('\\') ? 2 : 1;
            continue;
        }
        auto end = tail.find(close, open.size());
        if (end == tail.npos) { i += open.size(); continue; }
        auto math = tail.substr(open.size(), end - open.size());
        if (open == "$" && (math.empty() || math.find_first_of("\r\n") != math.npos ||
                            math.front() == ' ' || math.back() == ' ' || tail.substr(end).starts_with("$$"))) {
            ++i;
            continue;
        }
        auto length = end + close.size();
        if (length <= 3000 && mathOnly(formulaBody(tail.substr(0, length)))) {
            // Reserve room for the trailing text within the eight-message context budget.
            auto before = answer.substr(first, i - first);
            if (parts.size() + (before.size() + 2999) / 3000 + 1 +
                    (answer.size() - i - length + 2999) / 3000 > limit) break;
            plain(before);
            parts.push_back({string(tail.substr(0, length)), true});
            first = i + length;
        }
        i += length;
    }
    plain(answer.substr(first));
    return parts;
}

// Keep prose next to its numbered equations. Never put prose into TeX.
vector<ReplyPart> groupReply(const vector<ReplyPart>& parts, size_t perImage) {
    vector<ReplyPart> result;
    string caption, rows;
    size_t number = 0, count = 0;
    auto flush = [&] {
        if (!caption.empty()) result.push_back({std::move(caption), false});
        if (!rows.empty())
            result.push_back({"\\[\\begin{gathered}\n" + rows + "\n\\end{gathered}\\]", true});
        caption.clear();
        rows.clear();
        count = 0;
    };
    for (const auto& part : parts) {
        if (!part.formula) {
            if (&part == &parts.back() && count) flush();
            caption += part.body;
        } else {
            const string label = "(" + std::to_string(++number) + ")";
            caption += label;
            if (count) rows += "\\\\[6pt]\n";
            rows += label + "\\quad \\displaystyle {" + string(formulaBody(part.body)) + "}";
            if (++count == perImage) flush();
        }
        if (result.size() > 8) return {};
    }
    flush();
    if (result.size() > 8) return {};
    for (const auto& part : result)
        if (part.body.size() > 3000) return {};
    return result;
}
} // namespace

vector<ReplyPart> splitReply(string_view answer) {
    // Bound the planning pass; fall back to the original text-preserving budget.
    if (answer.size() <= 24000) {
        auto parts = parseReply(answer, 64);
        if (parts.size() <= 8) return parts;
        if (parts.size() < 64) {
            for (size_t n : {2, 3, 4}) {
                auto grouped = groupReply(parts, n);
                if (!grouped.empty()) return grouped;
            }
        }
    }
    return parseReply(answer, 8);
}

string renderFormula(const string& source) {
#ifdef __linux__
    auto math = formulaBody(source);
    require(math.size() <= 3000 && mathOnly(math), "不支持的公式");
    std::unique_ptr<FILE, decltype(&fclose)> in(std::tmpfile(), fclose), out(std::tmpfile(), fclose);
    require(in && out && fwrite(math.data(), 1, math.size(), in.get()) == math.size() &&
                fseek(in.get(), 0, SEEK_SET) == 0, "公式临时文件不可用");
    const int input = fileno(in.get()), output = fileno(out.get());
    const char* exe = std::getenv("MPA_LATEX2PNG");
    if (!exe || !*exe) exe = MPA_LATEX2PNG_PATH;
    const rlimit cpu{5, 5}, file{8 * MiB, 8 * MiB}, memory{512 * MiB, 512 * MiB};
    pid_t pid = fork();
    if (!pid) {
        int nullfd = open("/dev/null", O_WRONLY);
        if (nullfd < 0 || dup2(nullfd, 2) < 0 || setpgid(0, 0) || setrlimit(RLIMIT_CPU, &cpu) || setrlimit(RLIMIT_FSIZE, &file) ||
            setrlimit(RLIMIT_AS, &memory) || dup2(input, 0) < 0 || dup2(output, 1) < 0 ||
            close_range(3, ~0U, 0)) _exit(126);
        execl(exe, "latex2png", "-d", "240", static_cast<char*>(nullptr));
        _exit(127);
    }
    require(pid > 0, "无法启动公式渲染");
    setpgid(pid, pid);
    int status = 0;
    auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        auto done = waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) throw Error("公式进程异常");
        if (stopping || std::chrono::steady_clock::now() >= deadline) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            throw Error("公式渲染超时");
        }
        std::this_thread::sleep_for(20ms);
    }
    require(WIFEXITED(status) && !WEXITSTATUS(status) && !fseek(out.get(), 0, SEEK_END), "公式渲染失败");
    long size = ftell(out.get());
    require(size > 8 && size <= long(file.rlim_cur), "公式图片大小异常");
    rewind(out.get());
    string png(size, '\0');
    require(fread(png.data(), 1, size, out.get()) == png.size() && png.starts_with("\x89PNG\r\n\x1a\n"),
            "公式图片无效");
    return png;
#else
    (void)source;
    throw Error("公式渲染需要 Linux");
#endif
}
} // namespace mpa
