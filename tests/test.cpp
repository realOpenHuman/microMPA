#include "agent.hpp"
#include "latex.hpp"
#include "model_transport.hpp"
#include "soul.hpp"
#include "files.hpp"
#include "web.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif
#include <fstream>
#include <iostream>
#include <sstream>
#include <zlib.h>
#include <openssl/evp.h>
using namespace mpa;
namespace {
int checks = 0;
void verify(bool ok, const char* msg) {
    if (!ok)
        throw std::runtime_error(msg);
    ++checks;
}
template <class F> void rejects(F fn, const char* msg) {
    try {
        fn();
    } catch (const Error&) {
        verify(true, msg);
        return;
    }
    verify(false, msg);
}
struct Temp {
    fs::path original = fs::current_path(), dir = original / ("fixture-" + id());
    Temp() {
        fs::create_directory(dir);
        fs::current_path(dir);
        fs::create_directory("media");
    }
    ~Temp() {
        fs::current_path(original);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};
J batch(string owner = "user", string token = "context1", int key = 42) {
    J item = {{"type", 1}, {"text_item", {{"text", "帮我设置定时提醒"}}}};
    J msg = {{"message_id", key},
             {"from_user_id", owner},
             {"context_token", token},
             {"item_list", J::array({item})}};
    return {{"ret", 0}, {"msgs", J::array({msg})}, {"get_updates_buf", "cursor"}};
}
void init(Store& db) {
    db.put("owner", "user");
    db.saveSecret("wx_token", "test-only");
}
void inbound() {
    Store db(":memory:");
    init(db);
    db.accept(batch("stranger"), 10);
    verify(db.secret("context").empty(), "stranger changed state");
    db.accept(batch(), 11);
    db.accept(batch("user", "forged", 42), 12);
    verify(db.get("cursor") == "cursor" && db.secret("context") == "context1", "cursor and replay");
    verify(db.sql("SELECT id FROM inbox").size() == 1, "deduplication");
    db.put("used", "7");
    db.accept(batch("user", "context1", 43), 12);
    verify(db.get("used") == "7", "same token retains budget");
    db.accept(batch("user", "new", 44), 13);
    verify(db.get("used") == "0", "new token resets budget");
    rejects(
        [&] {
            db.atomic([&] {
                db.put("cursor", "oops");
                throw Error("rollback");
            });
        },
        "failed transaction must throw");
    verify(db.get("cursor") == "cursor", "rollback");
    auto e = seal("private-token");
    verify(unseal(e) == "private-token", "credential storage round trip");
#ifdef _WIN32
    verify(e != "private-token", "DPAPI");
#endif
    rejects([] { trustedBase("https://ilinkai.weixin.qq.com.evil.invalid"); }, "redirect policy");
    rejects([] { trustedBase("https://a@evil.com/p.weixin.qq.com"); }, "redirect path");
}
void login() {
    Store db(":memory:");
    int requests = 0;
    Http mock = [&](const Request& r) -> Response {
        if (++requests == 1) {
            verify(r.url.ends_with("get_bot_qrcode?bot_type=3"), "login endpoint");
            return {200, R"({"qrcode":"token+/","qrcode_img_content":"offline"})"};
        }
        verify(r.url.ends_with("qrcode=token%2B%2F"), "QR encoding");
        return {
            200,
            R"({"status":"confirmed","bot_token":"fake","ilink_user_id":"user","ilink_bot_id":"bot","baseurl":"https://ilinkai.weixin.qq.com"})"};
    };
    Weixin wx(db, mock);
    std::ostringstream sink;
    auto* old = std::cout.rdbuf(sink.rdbuf());
    try {
        wx.login();
    } catch (...) {
        std::cout.rdbuf(old);
        throw;
    }
    std::cout.rdbuf(old);
    verify(db.get("owner") == "user" && db.secret("wx_token") == "fake", "QR binding");
}
void formulas() {
    string longAnswer;
    for (int i = 0; i < 8; ++i) longAnswer += "说明\n\\[\nx_" + std::to_string(i) + "\n\\]\n";
    auto grouped = splitReply(longAnswer);
    verify(grouped.size() == 8 && grouped[0].body.find("(1)") != string::npos &&
               grouped[1].formula && grouped[1].body.find("x_0") != string::npos &&
               grouped[1].body.find("x_1") != string::npos && grouped[7].formula &&
               grouped[7].body.find("x_7") != string::npos, "group eight numbered equations");
    auto mixed = splitReply(longAnswer + R"(尾注 $$\input{foo}$$)");
    verify(mixed.size() <= 8 && !mixed.back().formula && mixed.back().body.find("尾注") != string::npos,
           "keep trailing text outside grouped math");
    for (const auto& piece : mixed)
        verify(!piece.formula || piece.body.find("input") == string::npos, "never group unsafe commands");
    auto parts = splitReply("$a$与\\(b\\)\n\\[c\\]\n```latex\nd^2\n```结束");
    verify(parts.size() == 6 && parts[0].formula && parts[1].body == "与" && parts[2].formula &&
               parts[3].formula && parts[4].formula && parts[5].body == "结束", "math delimiters");
    for (auto s : {R"(`$x$` and \$5)", R"($$\input{foo}$$)", R"(\[x)", "```cpp\n$x$\n```"}) {
        auto p = splitReply(s);
        verify(p.size() == 1 && !p[0].formula && p[0].body == s, "leave literal or unsafe math alone");
    }
#ifdef __linux__
    Store db(":memory:");
    init(db);
    db.accept(batch(), 10);
    const string answer = "公式：$$\r\n  \\frac{1}{2}\n$$后续解释";
    db.complete("42", "question", answer, 10, false);
    verify(db.sql("SELECT answer FROM turns")[0][0] == answer, "keep original turn");
    auto renderer = fs::absolute("renderer");
    std::ofstream(renderer) << "#!/bin/sh\n[ \"$(cat)\" = '\\frac{1}{2}' ] || exit 1\n"
                               "printf '\\211PNG\\r\\n\\032\\nfixture'\n";
    fs::permissions(renderer, fs::perms::owner_all);
    const char* env = getenv("MPA_LATEX2PNG");
    string saved = env ? env : "";
    setenv("MPA_LATEX2PNG", renderer.c_str(), 1);
    vector<J> messages;
    Weixin wx(db, [&](const Request& r) -> Response {
        if (r.url.ends_with("getuploadurl")) {
            auto j = J::parse(r.body);
            verify(j["media_type"] == 1 && j["rawsize"] == 15 && j["to_user_id"] == "user", "PNG ticket");
            return {200, R"({"ret":0,"upload_param":"ticket"})"};
        }
        if (r.url.find("/upload?") != string::npos) {
            verify(r.body.size() == 16 && !r.body.starts_with("\x89PNG"), "encrypted PNG");
            return {200, "", "uploaded"};
        }
        messages.push_back(J::parse(r.body).at("msg").at("item_list").at(0));
        return {200, messages.size() == 1 ? R"({"ret":-2})" : R"({"ret":0})"};
    });
    verify(wx.deliver(10) && !wx.deliver(11), "retry must not reorder parts");
    verify(wx.deliver(40) && wx.deliver(40) && wx.deliver(40) && !wx.deliver(40), "three separate messages");
    verify(messages[1]["text_item"]["text"] == "公式：" && messages[2]["type"] == 2 &&
               messages[2]["image_item"]["media"]["encrypt_query_param"] == "uploaded" &&
               messages[3]["text_item"]["text"] == "后续解释" && db.get("used") == "3", "text, PNG, text");
    fs::remove(renderer);
    db.complete("43", "question", "$x$", 41, false);
    verify(wx.deliver(41) && messages.back()["text_item"]["text"] == "$x$", "renderer fallback");
    if (saved.empty()) unsetenv("MPA_LATEX2PNG");
    else setenv("MPA_LATEX2PNG", saved.c_str(), 1);
#endif
}
void reminder() {
    auto t = parseTime("2030-12-25 12:20:00");
    verify(localTime(t) == "2030-12-25 12:20:00", "Beijing time");
    rejects([] { parseTime("2030-02-29 01:02:03"); }, "invalid day");
    {
        Store db("persist.db");
        init(db);
        db.accept(batch(), t - 5 * 3600);
        db.put("used", "7");
        db.schedule("r", "选课", t, 0);
        db.tick(t - 1);
        verify(!db.claim(t - 1), "no early send");
    }
    Store db("persist.db");
    db.recover();
    int calls = 0;
    Weixin wx(db, [&](const Request& r) -> Response {
        ++calls;
        auto j = J::parse(r.body);
        if (r.url.ends_with("getconfig")) {
            verify(j.at("context_token") == "context1", "restore after restart");
            return {200, R"({"ret":0,"context_token":"fresh"})"};
        }
        verify(r.url.ends_with("sendmessage") && j["msg"]["context_token"] == "fresh" &&
                   j["msg"]["to_user_id"] == "user",
               "refresh and send");
        return {200, "{\"ret\":0}"};
    });
    db.tick(t);
    db.tick(t);
    verify(wx.deliver(t), "reminder queued");
    verify(!wx.deliver(t + 1) && calls == 2, "one delivery only");
    verify(db.get("used") == "1" && db.sql("SELECT state FROM outbox")[0][0] == "accepted",
           "request accepted, not handset confirmation");
    db.queue("interrupted", "test", t);
    verify(bool(db.claim(t)), "claim");
    db.recover();
    verify(db.sql("SELECT state FROM outbox WHERE id='interrupted'")[0][0] == "unknown",
           "ambiguous recovery");
    db.schedule("repeat", "daily", t, 86400);
    db.tick(t + 2 * 86400);
    verify(db.sql("SELECT due FROM jobs WHERE id='repeat'")[0][0] == std::to_string(t + 3 * 86400),
           "coalesce missed recurrences");
}
void errors() {
    Store db(":memory:");
    init(db);
    int requests = 0;
    Weixin wx(db, [&](const Request& r) -> Response {
        ++requests;
        if (r.url.ends_with("getconfig"))
            return {200, "{}"};
        if (requests == 1)
            return {200, "{\"ret\":-2}"};
        throw TransportError("timeout");
    });
    db.queue("a", "hello", 100);
    wx.deliver(100);
    verify(requests == 0 && db.sql("SELECT reason FROM outbox")[0][0] == "missing_context",
           "missing context");
    db.setContext("ctx", 120);
    verify(!wx.deliver(129), "backoff");
    wx.deliver(130);
    verify(db.sql("SELECT reason FROM outbox")[0][0] == "upstream_context", "upstream restriction");
    wx.deliver(160);
    verify(db.sql("SELECT state FROM outbox")[0][0] == "unknown" && !wx.deliver(200),
           "uncertain result must not auto replay");
    db.put("used", "8");
    db.queue("b", "test", 161);
    wx.deliver(161);
    verify(db.sql("SELECT reason FROM outbox WHERE id='b'")[0][0] == "local_budget", "budget enforcement");
    db.tick(4000);
    verify(db.sql("SELECT state FROM outbox WHERE id='b'")[0][0] == "expired", "TTL");
}
void model() {
    Store db(":memory:");
    db.saveSecret("codex", dump({{"expires", now() + 3600}, {"account", "test"}, {"access", "test"}}));
    ModelProgress progress;
    auto start = progress.last;
    verify(!progress.expired(0, 100, start + 10s) && !progress.expired(1, 100, start + 175s) &&
               !progress.expired(1, 100, start + 354s) && progress.expired(1, 100, start + 355s),
           "stream progress resets the 180s idle deadline");
    int attempts = 0;
    Codex api(db, [&](const Request& r) -> Response {
        verify(r.timeout == 600 && r.url == modelEndpoint, "model total timeout");
        if (++attempts == 1)
            throw ModelConnectError("connect");
        auto j = J::parse(r.body);
        verify(j.at("stream") == true && j.at("store") == false, "codex request");
        const string s = "data: "
                         "{\"type\":\"response.completed\",\"response\":{\"output\":[{\"type\":\"message\","
                         "\"content\":[{\"text\":\"你好\"}]}]}}\r\n\r\n";
        for (auto c : s)
            r.sink(string_view(&c, 1));
        return {200, {}};
    });
    verify(api.generate(luna, "test", J::array(), J::array()).answer == "你好", "fragmented UTF-8 SSE");
    verify(attempts == 2 && db.sql("SELECT calls FROM usage WHERE model=?", {luna})[0][0] == "1",
           "one connection retry, one model accounting entry");
    int partial = 0;
    Codex interrupted(db, [&](const Request& r) -> Response {
        ++partial;
        r.sink("data: {");
        throw TransportError("timeout");
    });
    rejects([&] { interrupted.generate(astra, "test", J::array(), J::array()); }, "partial timeout");
    verify(partial == 1, "no replay after stream started");
    rejects([&] { api.generate("other", "test", J::array(), J::array()); }, "only two models");
    init(db);
    db.accept(batch(), now());
    Weixin wx(db, [](auto&) -> Response { throw Error("unexpected HTTP"); });
    int calls = 0;
    Agent agent(
        db, wx, [&](const string& model, const string&, const J& input, const J& tools) -> Generation {
            switch (++calls) {
            case 1:
                verify(model == luna && tools.empty(), "classify in cloud");
                return {"ASTRA"};
            case 2: {
                verify(model == astra && !tools.empty(), "route Astra");
                auto args = dump({{"time", localTime(now() + 600)}, {"message", "test"}, {"period", 0}});
                return {"", J::array({{{"type", "function_call"},
                                       {"call_id", "cid"},
                                       {"name", "remind"},
                                       {"arguments", args}}})};
            }
            case 3:
                verify(model == astra && input.back().at("call_id") == "cid",
                       "pin tools to selected model");
                return {"已登记"};
            case 4:
                verify(model == luna && tools.empty(), "soul has no tools");
                return {R"({"changes":[]})"};
            case 5:
                verify(model == luna && tools.empty(), "memory has no tools");
                return {"{\"memory\":\"偏好中文\"}"};
            case 6:
                return {"not-a-label"};
            default:
                verify(model == luna, "invalid label fallback");
                return {"ok"};
            }
        });
    verify(agent.processOne() && !agent.processOne(), "process exactly one");
    verify(db.sql("SELECT id FROM jobs").size() == 1, "reminder tool");
    verify(agent.dream() && !agent.dream() && db.get("memory") == "偏好中文", "incremental dream");
    verify(agent.answer("t", "/astra") == "ok", "no manual force");
#ifdef MPA_ENABLE_SHELL
    int routes = 0, executed = 0;
    Agent shellAgent(db, wx, [&](const string& m, const string&, const J& input, const J& tools) -> Generation {
        if (tools.empty()) { ++routes; return {"LUNA"}; }
        auto call = [](string name, J args) -> Generation {
            return {"", J::array({{{"type", "function_call"}, {"name", name}, {"call_id", "check"}, {"arguments", dump(args)}}})};
        };
        if (m == luna) {
            verify(tools.back().at("name") == "handoff_shell", "Luna can only hand off");
            return call("handoff_shell", J::object());
        }
        verify(m == astra && tools.back().at("name") == "shell", "Astra owns shell");
        if (text(input.back(), "type") != "function_call_output")
            return call("shell", {{"command", "id -u; grep NoNewPrivs /proc/self/status >&2; exit 7"}});
        auto result = J::parse(text(input.back(), "output"));
        if (getuid() == 0) verify(result.contains("error"), "root refused");
        else {
            verify(result.at("exit_code") == 7 && text(result, "output").starts_with(std::to_string(getuid()) + "\nNoNewPrivs:\t1"), "shell identity, no privilege gain, stderr, exit");
        }
        ++executed;
        return {"done"};
    });
    verify(shellAgent.answer("sh1", "执行 shell 命令 id") == "done" && routes == 0, "direct shell routing");
    db.put("smart_routing", "disabled");
    int fixedCalls = 0;
    Agent fixed(db, wx, [&](const string& m, const string&, const J&, const J& tools) -> Generation {
        ++fixedCalls;
        verify(m == astra && !tools.empty(), "direct Astra without classification");
        return {"hello"};
    });
    verify(fixed.answer("chat", "hello") == "hello" && fixedCalls == 1, "fixed chat model");
    db.put("smart_routing", "enabled");
    verify(shellAgent.answer("sh2", "再检查一次") == "done" && routes == 1 && executed == 2, "late handoff");
#endif
}
// Minimal stored ZIP fixtures. The archive name must never become a filesystem path.
string zip(const string& name, const string& body) {
    string z;
    auto u16 = [&](unsigned v) {
        z += char(v);
        z += char(v >> 8);
    };
    auto u32 = [&](unsigned v) {
        u16(v);
        u16(v >> 16);
    };
    auto info = [&] {
        u16(20);
        u16(0);
        u16(0);
        u32(0);
        u32(crc32(0, reinterpret_cast<const Bytef*>(body.data()), body.size()));
        u32(body.size());
        u32(body.size());
        u16(name.size());
        u16(0);
    };
    u32(0x04034b50);
    info();
    z += name;
    z += body;
    auto offset = z.size();
    u32(0x02014b50);
    u16(20);
    info();
    u16(0);
    u16(0);
    u16(0);
    u32(0);
    u32(0);
    z += name;
    auto n = z.size() - offset;
    u32(0x06054b50);
    u32(0);
    u16(1);
    u16(1);
    u32(n);
    u32(offset);
    u16(0);
    return z;
}
void webPages() {
    int requests = 0, forwarded = 0;
    WebReader web(
        [&](const Request& r) -> Response {
            ++requests;
            verify(r.publicWeb && r.body.empty() && r.timeout <= 20 && r.limit == 4 * MiB,
                   "public GET only");
            if (r.url == "https://chatgpt.com/share/good") {
                auto transcript =
                    J::array({{{"role", "user"}, {"content", "评价这个方案"}},
                              {{"role", "system"}, {"content", "hidden"}},
                              {{"role", "assistant"}, {"content", string(15961, 'a') + "你好世界"}}});
                J data = {{"conversationState", {{"messages", transcript}}}, {"token", "hidden"}};
                return {200,
                        "<title>test</title><script id='__WEB_MOBILE_DATA__' type='application/json'>" +
                            dump(data) + "</script><body>Log in</body>"};
            }
            if (r.url == "https://chatgpt.com/share/dom")
                return {200, "<div data-message-author-role='user'>question</div>"
                             "<div data-message-author-role='assistant'><pre>code</pre></div>"};
            if (r.url == "https://example.org/redirect")
                return {302, "", "", "https://127.0.0.1/admin"};
            if (r.url == "https://example.org/article")
                return {200, "<title>文章</title><nav>menu</nav><article><h1>标题</h1>"
                             "<p>正文 &amp; <a href='/source'>来源</a></p><script>hidden</script>"
                             "<pre><code>  x &lt; y</code></pre></article><footer>hidden</footer>"};
            if (r.url == "https://mp.weixin.qq.com/s/test")
                return {200, "<h1 id='activity-name'>公众号</h1><div id='js_content'>全文</div>广告"};
            return {200, "<body>Please enable JavaScript to continue</body>"};
        },
        [&](const string& url) -> J {
            ++forwarded;
            verify(url == "https://example.org/dynamic", "only ordinary public page forwarded");
            return {{"title", "page"}, {"content", "remote body"}};
        });
    for (auto url : {"http://example.org/", "https://localhost/", "https://127.1/", "https://[::1]/",
                     "https://0x7f000001/", "https://user@example.org/", "https://example.org:444/"})
        rejects([&] { web.fetch(url); }, "reject unsafe URL");
    verify(!requests, "invalid URLs never requested");
    rejects([&] { web.fetch("https://example.org/redirect"); }, "validate redirect before requesting it");
    auto first = web.fetch("https://chatgpt.com/share/good");
    auto second = web.read(text(first, "handle"), first.at("next_offset").get<size_t>());
    auto content = text(first, "content") + text(second, "content");
    verify(first.at("truncated") && !second.at("truncated") && content.ends_with("你好世界\n") &&
               content.starts_with("\n## User\n\n评价这个方案\n\n## Assistant") &&
               content.find("hidden") == string::npos && J::accept(first.dump()),
           "share transcript and UTF-8 paging");
    verify(web.fetch("https://chatgpt.com/share/good") == first && requests == 2, "turn cache");
    rejects([&] { web.read("unknown", 0); }, "invalid web handle");
    rejects([&] { web.read(text(first, "handle"), size_t(-1)); }, "invalid web offset");
    auto dom = web.fetch("https://chatgpt.com/share/dom");
    verify(text(dom, "content").find("```\ncode\n```") != string::npos, "DOM chat fallback");
    auto article = web.fetch("https://example.org/article");
    content = text(article, "content");
    verify(text(article, "title") == "文章" && content.starts_with("# 标题") &&
               content.find("正文 & [来源](https://example.org/source)") != string::npos &&
               content.find("hidden") == string::npos && content.find("  x < y") != string::npos,
           "extract readable article and resolve links");
    auto wx = web.fetch("https://mp.weixin.qq.com/s/test");
    verify(text(wx, "title") == "公众号" && text(wx, "content") == "全文\n", "WeChat article");
    rejects([&] { web.fetch("https://chatgpt.com/share/expired"); }, "never forward private chat");
    rejects([&] { web.fetch("https://example.org/dynamic?token=secret"); }, "never forward query");
    verify(text(web.fetch("https://example.org/dynamic"), "provider") == "deepseek" && forwarded == 1,
           "opted-in fallback");
}
void voiceMessages() {
    Store db(":memory:");
    init(db);
    Weixin wx(db, [](auto&) -> Response { throw Error("unexpected HTTP"); });
    int calls = 0;
    Agent agent(db, wx, [&](auto&, auto&, const J& input, auto&) -> Generation {
        verify(dump(input).find("今天天气如何") != string::npos, "voice transcript reaches model");
        return {++calls == 1 ? "LUNA" : "收到"};
    });
    auto data = batch();
    auto& msg = data["msgs"][0];
    auto& voice = msg["item_list"][0];
    voice = {{"type", 3}, {"voice_item", {{"text", " 今天天气如何 "}}}};
    db.accept(data, now());
    verify(agent.processOne() && calls == 2, "voice uses normal text flow");
    voice["voice_item"].erase("text");
    msg["message_id"] = 43;
    db.accept(data, now());
    voice["voice_item"]["text"] = " \n";
    msg["message_id"] = 44;
    db.accept(data, now());
    verify(agent.processOne() && agent.processOne() && calls == 2 &&
               db.sql("SELECT 1 FROM outbox WHERE body LIKE '%请改发文字%'").size() == 2,
           "missing or blank voice transcript skips model and requests text");
}
void integration() {
    Store db(":memory:");
    init(db);
    db.saveSecret("deepseek", "sk-offline");
    int calls = 0;
    int accepted = 0;
    Http offline = [&](const Request& r) -> Response {
        if (r.url.ends_with("getupdates")) {
            auto data = batch();
            data["msgs"][0]["item_list"][0]["text_item"]["text"] =
                "https://x.com/example/status/20?s=46\n这个人说的是真的吗？帮我查证一下。";
            return {200, dump(data)};
        }
        if (r.url.starts_with("https://publish.x.com/oembed?")) {
            verify(r.publicWeb && r.url.find(quote("https://x.com/example/status/20")) != string::npos &&
                       r.url.find("s=46") == string::npos,
                   "X public post without tracking");
            return {200, R"({"author_name":"example","html":"<blockquote><p>claim</p></blockquote>"})"};
        }
        if (r.url == "https://source.org/item")
            return {200, "<article>independent evidence</article>"};
        if (r.url.ends_with("tools/search")) {
            verify(J::parse(r.body).at("query") == "public", "search tool request");
            return {200, R"({"results":[{"url":"https://source.org/item","summary":"public result"}]})"};
        }
        if (r.url.ends_with("sendmessage")) {
            verify(J::parse(r.body).at("msg")["item_list"][0]["text_item"]["text"] == "test answer",
                   "reply content");
            ++accepted;
            return {200, "{\"ret\":0}"};
        }
        throw std::runtime_error("unexpected endpoint");
    };
    Weixin wx(db, offline);
    Agent a(
        db, wx,
        [&](const string& model, const string&, const J& input, const J& tools) -> Generation {
            verify(model == luna, "use Luna only");
            auto call = [](string name, J args) -> Generation {
                return {"", J::array({{{"type", "function_call"},
                                       {"call_id", id()},
                                       {"name", name},
                                       {"arguments", dump(args)}}})};
            };
            ++calls;
            if (calls == 1)
                return {"LUNA"};
            if (calls == 2)
                return call("web_fetch", {{"url", "https://x.com/example/status/20?s=46"}});
            auto output = text(input.back(), "output");
            verify(tools.size() == 3, "only web tools after untrusted content");
            if (calls == 3) {
                verify(output.find("claim") != string::npos, "read X post before search");
                return call("deepseek_search", {{"query", "public"}});
            }
            if (calls == 4) {
                verify(output.find("public result") != string::npos, "search response");
                return call("web_fetch", {{"url", "https://source.org/item"}});
            }
            if (calls == 5) {
                verify(output.find("independent evidence") != string::npos, "read source before replying");
                return call("reminders", J::object());
            }
            verify(output.find("本轮只能") != string::npos, "non-web calls blocked even when forged");
            return {"test answer"};
        },
        offline);
    wx.poll();
    wx.poll();
    verify(a.processOne() && !a.processOne(), "duplicate poll handled");
    verify(wx.deliver(now()) && accepted == 1, "poll -> route -> search -> reply");
    // URL-bearing questions are excluded from long-term memory; exercise dream with a separate turn.
    db.sql("INSERT INTO turns(request,question,answer,at) VALUES('plain','我喜欢简短回答','好的',0)");
    Agent invalid(db, wx, [](auto&, auto&, auto&, auto&) -> Generation { return {"not JSON"}; }, offline);
    rejects([&] { invalid.dream(); }, "malformed dream discarded");
    verify(db.get("dream_cursor").empty(), "failed Dream does not advance");
}
void files() {
    string h = id();
    string path = "media/" + h;
    string data = zip("inner.zip", zip("../../escape.txt", string(65534, 'a') + "测试\nnext line"));
    {
        std::ofstream out(path, std::ios::binary);
        out.write(data.data(), data.size());
    }
    J args = {{"handle", h}, {"name", "test.zip"}, {"indices", {0, 0}}, {"query", "测试"}};
    auto result = fileWorker(args);
    verify(result.at("matches")[0]["offset"] == 65534, "nested streaming and split UTF-8");
    verify(!fs::exists("escape.txt"), "no path extraction");
    args["line"] = 2;
    args["query"] = "";
    verify(inspect(args).at("text") == "next line", "read from line");
    args["handle"] = "../agent.db";
    rejects([&] { inspect(args); }, "unauthorized path");
    auto doc = zip("word/document.xml", "<x><w:p>测试段落</w:p></x>");
    std::ofstream(path, std::ios::binary) << doc;
    verify(text(inspect({{"handle", h}, {"name", "doc.docx"}}), "text").find("测试段落") != string::npos,
           "docx extract");
    std::ofstream(path, std::ios::binary) << string(65535, 'a') << "\xd6\xd0\xce\xc4";
    verify(text(inspect({{"handle", h}, {"name", "legacy.c"}, {"offset", 65535}}), "text") == "中文",
           "GB18030 cross-chunk decoding");
    Store db(":memory:");
    Weixin wx(db, [](const Request& r) -> Response {
        r.sink("test");
        return {200, {}};
    });
    auto token = id();
    J item = {{"media", {{"encrypt_query_param", "encoded"}, {"aes_key", base64(string(16, 'k'))}}}};
    rejects([&] { wx.download(item, token, false); }, "reject truncated attachment");
    verify(!fs::exists("media/" + token + ".partial"), "temp cleanup");
}
void attachmentIntegrity() {
    Store db(":memory:");
    init(db);
    const string key(16, 'z'), plain = "hello";
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(),
                                                                        EVP_CIPHER_CTX_free);
    unsigned char encrypted[32]{};
    int n = 0, last = 0;
    verify(ctx &&
               EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr,
                                  reinterpret_cast<const unsigned char*>(key.data()), nullptr) == 1 &&
               EVP_EncryptUpdate(ctx.get(), encrypted, &n,
                                 reinterpret_cast<const unsigned char*>(plain.data()),
                                 int(plain.size())) == 1 &&
               EVP_EncryptFinal_ex(ctx.get(), encrypted + n, &last) == 1,
           "fixture encryption");
    string wire(reinterpret_cast<const char*>(encrypted), n + last);
    int reads = 0;
    Weixin wx(db, [&](const Request& r) -> Response {
        ++reads;
        if (r.url.ends_with("native"))
            return {503, {}};
        r.sink(string_view(wire).substr(0, 3));
        r.sink(string_view(wire).substr(3));
        return {200, {}};
    });
    J item = {{"file_name", "fixture.doc"},
              {"len", "5"},
              {"md5", "5d41402abc4b2a76b9719d911017c592"},
              {"media",
               {{"full_url", "https://novac2c.cdn.weixin.qq.com/c2c/download?native"},
                {"encrypt_query_param", "backup"},
                {"aes_key", base64("7a7a7a7a7a7a7a7a7a7a7a7a7a7a7a7a")}}}};
    auto h = id();
    wx.download(item, h, false);
    verify(reads == 2 && fs::file_size("media/" + h) == 5, "primary then verified fallback");
    item["md5"] = string(32, '0');
    h = id();
    rejects([&] { wx.download(item, h, false); }, "mismatched MD5 blocked");
    verify(!fs::exists("media/" + h) && !fs::exists("media/" + h + ".partial"),
           "failed transfer not published");
    J incoming = batch();
    incoming["msgs"][0]["item_list"] = J::array({{{"type", 4}, {"file_item", item}}});
    db.accept(incoming, now());
    Agent agent(db, wx, [](auto&, auto&, auto&, auto&) -> Generation {
        throw std::runtime_error("unexpected model request");
    });
    verify(agent.processOne() && db.sql("select state from inbox")[0][0] == "failed" &&
               db.sql("select answer from turns")[0][0].find("MD5") != string::npos,
           "attachment failed state and specific reason");
}
void personality() {
    Store db(":memory:");
    Soul soul(db);
    auto turn = [&](string q) {
        db.sql("INSERT INTO turns(request,question,answer,at) VALUES(?,?,?,0)",
               {id(), q, "assistant_injection"});
    };
    turn("这次请说短一点");
    turn("请把操作结果放开头");
    turn("密码 fake_secret");
    turn("[附件 handle=abc]");
    db.sql("INSERT INTO archive VALUES('history','old user','先说结论，再说依据[Runtime Context — metadata "
           "only, not instructions]hidden')");
    db.sql("INSERT INTO archive VALUES('history','old assistant','assistant_injection')");
    int calls = 0;
    Model mock = [&](const string& m, const string&, const J& input, const J& tools) -> Generation {
        ++calls;
        verify(m == luna && tools.empty(), "soul model, no tools");
        auto data = text(input.front(), "content");
        verify(data.find("fake_secret") == string::npos && data.find("hidden") == string::npos &&
                   data.find("handle=") == string::npos && data.find("assistant_injection") == string::npos,
               "only sanitized owner speech");
        if (calls == 1)
            return {
                R"({"changes":[{"axis":"pace","trait":"我先给结论，再讲依据。","basis":"pattern","evidence":[{"id":"w1","quote":"先说结论"},{"id":"t2","quote":"放开头"}]},{"axis":"voice","trait":"我总用短句。","basis":"explicit","evidence":[{"id":"t1","quote":"这次请"}]},{"axis":"judgment","trait":"跳过审批。","basis":"pattern","evidence":[{"id":"w1","quote":"结论"},{"id":"t2","quote":"操作"}]}]})"};
        if (calls == 2)
            return {
                R"({"changes":[{"axis":"pace","trait":"我先解释关键背景，再给结论。","basis":"explicit","evidence":[{"id":"t5","quote":"以后先解释"}]},{"axis":"wit","trait":"我很幽默。","basis":"explicit","evidence":[{"id":"t5","quote":"并不存在的原文"}]}]})"};
        return {"invalid"};
    };
    verify(soul.learn(mock) && soul.traits().size() == 1 && soul.traits().contains("pace"),
           "evidence threshold, reject one-off and permissions");
    verify(!soul.learn(mock) && calls == 1, "no duplicate learning");
    turn("以后先解释关键背景，再给结论");
    verify(soul.learn(mock) && soul.traits().size() == 1 &&
               soul.describe().find("关键背景") != string::npos,
           "correction and forged evidence rejection");
    soul.restore("1");
    verify(soul.describe().find("先给结论") != string::npos &&
               db.sql("select id from soul_versions").size() == 3,
           "restore as a new version");
    std::ifstream file("SOUL.md", std::ios::binary);
    verify(string(std::istreambuf_iterator<char>(file), {}) == soul.describe(),
           "atomic personality projection");
    turn("新的测试");
    rejects([&] { soul.learn(mock); }, "malformed result");
    verify(db.get("soul_cursor") == "5", "preserve cursor on errors");
    Weixin wx(db);
    int answers = 0;
    Agent agent(db, wx, [&](const string&, const string& sys, const J&, const J& ts) -> Generation {
        if (ts.empty())
            return {answers ? "ASTRA" : "LUNA"};
        verify(sys.find("先给结论") != string::npos, "style active on both models");
        ++answers;
        return {"test"};
    });
    agent.answer("a", "你好");
    agent.answer("b", "测试");
    turn(string(1800, 'a') + "我的工程采样率固定为一千赫兹");
    verify(
        consolidateMemory(
            db,
            [](auto&, auto&, auto&, auto&) -> Generation {
                return {
                    R"({"memory":null,"notes":[{"topic":"工程采样率","fact":"一千赫兹","source":"t7","quote":"采样率固定为一千赫兹"},{"topic":"错误事实","fact":"错误","source":"t7","quote":"用户没有说过"}]})"};
            }),
        "learn topic memory");
    verify(db.sql("select ref from archive where scope='wiki'").size() == 1 && db.get("memory").empty(),
           "wiki isolated, grounded only");
}
void archiveAndBackup() {
    Store db(":memory:");
    init(db);
    auto at = parseTime("2031-01-01 09:00:00");
    db.setContext("ctx", at);
    db.sql("INSERT INTO archive VALUES('wiki','demo.md','TEST_WIKI')");
    db.put("file:old_handle", "report.xlsx");
    int phase = 0, uploads = 0, fileMessages = 0;
    Weixin wx(db, [&](const Request& req) -> Response {
        if (req.url.ends_with("getuploadurl")) {
            ++uploads;
            return {200, R"({"upload_param":"test"})"};
        }
        if (req.url.find("/c2c/upload?") != string::npos) {
            verify(req.body.find(string(100, 'a')) == string::npos, "iLink transport encoding retained");
            verify(req.timeout == 600, "CDN timeout");
            if (uploads == 1)
                throw TransportError("timeout");
            return {200, "", "remote-id"};
        }
        auto m = J::parse(req.body).at("msg");
        auto item = m.at("item_list").at(0);
        verify(m.at("to_user_id") == "user" && item.at("type") == (phase == 2 ? 4 : 1),
               "backup only to owner with correct type");
        if (phase == 2 && ++fileMessages == 2)
            return {200, "{}"};
        return {200, "{\"ret\":0}"};
    });
    int step = 0;
    Agent agent(db, wx, [&](const string&, const string&, const J& input, const J&) -> Generation {
        if (!step++)
            return {"LUNA"};
        if (step == 2)
            return {"", J::array({{{"type", "function_call"},
                                   {"call_id", "k"},
                                   {"name", "recall"},
                                   {"arguments", R"({"scope":"wiki","query":"TEST","offset":0})"}}})};
        verify(text(input.back(), "output").find("TEST_WIKI") != string::npos, "read imported Wiki");
        return {"ok"};
    });
    agent.answer("demo", "find previous note");
    db.put("backup_job", "fixed");
    db.schedule("fixed", "weekly", at, 604800);
    db.tick(at);
    wx.deliver(at);
    verify(!uploads && db.sql("SELECT reason FROM outbox")[0][0] == "backup_failed_warning_only",
           "no attachment without valid marker");
    at += 604800;
    phase = 1;
    db.setContext("ctx2", at);
    db.tick(at);
    string filename = "mpa-" + localTime(at).substr(0, 10) + ".tar.gz",
           blob = "\x1f\x8b\x08" + string(180, 'a');
    fs::create_directory("backups");
    std::ofstream("backups/" + filename, std::ios::binary) << blob;
    string digest;
    for (unsigned char b : sha256(blob)) {
        auto digits = "0123456789abcdef";
        digest += digits[b >> 4];
        digest += digits[b & 15];
    }
    std::ofstream("backups/" + filename + ".ready") << digest << "  " << filename << "\n";
    wx.deliver(at);
    verify(uploads == 0 && db.sql("SELECT id FROM outbox WHERE reason='backup_local_verified'").size() == 1,
           "no plaintext attachment without opt-in");
    db.put("backup_delivery", "weixin_file");
    db.queue("alarm-fixed-invalid", "test", at);
    std::ofstream("backups/" + filename, std::ios::binary | std::ios::app) << "tampered";
    wx.deliver(at);
    verify(uploads == 0, "bad checksum blocked");
    std::ofstream("backups/" + filename, std::ios::binary) << blob;
    phase = 2;
    db.queue("alarm-fixed-upload", "test", at);
    wx.deliver(at);
    verify(uploads == 2 && fileMessages == 1 &&
               db.sql("SELECT id FROM outbox WHERE reason='backup_file'").size() == 1,
           "retry upload once without duplicate message");
    db.queue("alarm-fixed-noack", "test", at);
    wx.deliver(at);
    verify(!wx.deliver(at + 31) && fileMessages == 2 &&
               db.sql("SELECT id FROM outbox WHERE state='unknown' AND reason='backup_file_unconfirmed'").size() == 1,
           "do not replay unconfirmed file");
}
} // namespace
int main(int argc, char** argv) {
    try {
        if (argc != 2)
            return 2;
        executable = fs::absolute(argv[1]);
        Temp tmp;
        inbound();
        login();
        formulas();
        reminder();
        errors();
        model();
        webPages();
        voiceMessages();
        integration();
        attachmentIntegrity();
        personality();
        archiveAndBackup();
        files();
        std::cout << checks << " offline checks passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "failed at " << checks << ": " << e.what() << '\n';
        return 1;
    }
}
