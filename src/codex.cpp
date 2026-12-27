#include "codex.hpp"
#include "model_transport.hpp"
#include <thread>
#include <iostream>
#include <map>
namespace mpa {
namespace {
const string client = "app_EMoamEEZ73f0CkXaXp7hrann", callback = "http://localhost:1455/auth/callback";
string form(const J& data) {
    string result;
    for (auto& [k, v] : data.items()) {
        if (!result.empty())
            result += '&';
        result += quote(k) + "=" + quote(v.get<string>());
    }
    return result;
}
string account(const string& token) {
    // Read only the account hint from the provider-issued response, never use claims to authorize inbound
    // requests.
    auto a = token.find('.'), b = token.find('.', a + 1);
    if (a == string::npos || b == string::npos)
        return {};
    J claims = J::parse(decode64(token.substr(a + 1, b - a - 1)), nullptr, false);
    if (!claims.is_object())
        return {};
    return text(claims.value("https://api.openai.com/auth", J::object()), "chatgpt_account_id");
}
class Events {
    string tail;
    J final;
    void line(string s) {
        if (s.ends_with('\r'))
            s.pop_back();
        if (s.starts_with("data:"))
            s.erase(0, 5);
        else if (!s.starts_with('{'))
            return;
        if (s == " [DONE]" || s == "[DONE]")
            return;
        auto event = J::parse(s, nullptr, false);
        if (!event.is_object())
            return;
        auto kind = text(event, "type");
        if (kind == "response.completed")
            final = event.at("response");
        else if (kind == "response.failed" || kind == "error" || kind == "response.incomplete")
            throw Error("Codex 返回失败或未完成");
        else if (event.contains("output") && text(event, "status") == "completed")
            final = std::move(event);
    }

  public:
    void add(string_view chunk) {
        while (!chunk.empty()) {
            auto n = chunk.find('\n');
            tail.append(chunk.substr(0, n));
            require(tail.size() <= 3 * MiB, "模型单事件过大");
            if (n == string_view::npos)
                return;
            line(std::move(tail));
            tail.clear();
            chunk.remove_prefix(n + 1);
        }
    }
    J usage() const {
        return final.is_object() ? final.value("usage", J::object()) : J::object();
    }
    Generation finish() {
        if (!tail.empty())
            line(std::move(tail));
        require(final.is_object() && final.contains("output") && final["output"].is_array(),
                "Codex 流没有完成事件");
        Generation g;
        g.output = std::move(final["output"]);
        for (auto& item : g.output)
            if (text(item, "type") == "message") {
                for (auto& p : item.value("content", J::array()))
                    g.answer += text(p, "text", text(p, "refusal"));
            }
        return g;
    }
};
} // namespace
J Codex::exchange(const J& fields) {
    auto result = checkedJson(send({"https://auth.openai.com/oauth/token",
                                    form(fields),
                                    {"Content-Type: application/x-www-form-urlencoded"}}));
    auto token = text(result, "access_token");
    checkHeader(token);
    auto aid = account(token);
    if (aid.empty())
        aid = account(text(result, "id_token"));
    checkHeader(aid);
    string refresh = text(result, "refresh_token", text(fields, "refresh_token"));
    checkHeader(refresh);
    J c = {{"access", token},
           {"account", aid},
           {"refresh", refresh},
           {"expires", now() + result.value("expires_in", 3600)}};
    db.saveSecret("codex", dump(c));
    return c;
}
J Codex::credentials() {
    auto saved = db.secret("codex");
    require(!saved.empty(), "请先运行 mpa login-codex");
    auto c = J::parse(saved);
    if (c.value("expires", Time(0)) <= now() + 90)
        return exchange(
            {{"client_id", client}, {"grant_type", "refresh_token"}, {"refresh_token", c.at("refresh")}});
    return c;
}
void Codex::login() {
    auto state = id(), verifier = url64(randomBytes(48));
    J args = {{"client_id", client},
              {"response_type", "code"},
              {"redirect_uri", callback},
              {"scope", "openid profile email offline_access"},
              {"code_challenge", url64(sha256(verifier))},
              {"code_challenge_method", "S256"},
              {"state", state},
              {"id_token_add_organizations", "true"},
              {"codex_cli_simplified_flow", "true"}};
    std::cout << "在浏览器中打开以下地址，登录后将完整 localhost "
                 "回调地址粘贴到本窗口。不要分享链接。\nhttps://auth.openai.com/oauth/authorize?"
              << form(args) << "\n回调地址：" << std::flush;
    string url = readHiddenLine();
    require(url.starts_with(callback + "?"), "回调地址不匹配");
    std::map<string, string> values;
    size_t pos = callback.size() + 1;
    while (pos < url.size()) {
        auto end = url.find('&', pos);
        auto field = url.substr(pos, end - pos);
        auto eq = field.find('=');
        if (eq != string::npos)
            values[field.substr(0, eq)] = unquote(field.substr(eq + 1));
        if (end == string::npos)
            break;
        pos = end + 1;
    }
    require(values["state"] == state && !values["code"].empty(), "授权状态不匹配");
    exchange({{"grant_type", "authorization_code"},
              {"client_id", client},
              {"code", values["code"]},
              {"redirect_uri", callback},
              {"code_verifier", verifier}});
    log("Codex 独立授权已保存");
}
Generation Codex::generate(const string& model, const string& instructions, const J& input,
                           const J& tools) {
    require(model == luna || model == astra, "不支持的模型");
    J c = credentials();
    J body = {{"model", model}, {"instructions", instructions},
              {"input", input}, {"store", false},
              {"stream", true}, {"include", J::array({"reasoning.encrypted_content"})}};
    if (!tools.empty()) {
        body["tools"] = tools;
        body["parallel_tool_calls"] = false;
    }
    Request req{modelEndpoint,
                dump(body),
                {"Content-Type: application/json", "Accept: text/event-stream",
                 "Authorization: Bearer " + text(c, "access"), "chatgpt-account-id: " + text(c, "account"),
                 "OpenAI-Beta: responses=experimental", "originator: myPersonalAgent"},
                600,
                12 * MiB};
    Events events;
    req.sink = [&](string_view b) { events.add(b); };
    Response r{};
    try {
        r = send(req);
    } catch (const ModelConnectError&) {
        // Only the unsent HTTP request is safe to retry, not the agent/tool loop.
        if (stopping)
            throw;
        log("model connection failed before send; retrying once");
        std::this_thread::sleep_for(1s);
        if (stopping)
            throw;
        r = send(req);
    }
    require(r.status == 200, "Codex HTTP " + std::to_string(r.status));
    auto generation = events.finish();
    auto usage = events.usage();
    db.sql("INSERT INTO usage(day,model,calls,input,output) VALUES(?,?,1,?,?) ON CONFLICT(day,model) DO "
           "UPDATE SET calls=calls+1,input=input+excluded.input,output=output+excluded.output",
           {localTime(now()).substr(0, 10), model, text(usage, "input_tokens", "0"),
            text(usage, "output_tokens", "0")});
    return generation;
}
} // namespace mpa
