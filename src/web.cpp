#include "web.hpp"
#include <curl/curl.h>
#include <libxml/HTMLparser.h>
#include <libxml/uri.h>
#include <algorithm>
#include <cctype>
#include <regex>

namespace mpa {
namespace {
struct Target {
    string url, host, path;
    bool chat() const {
        return host == "chatgpt.com" || host == "www.chatgpt.com" || host == "chat.openai.com";
    }
    bool x() const {
        return host == "x.com" || host == "www.x.com" || host == "mobile.x.com" || host == "twitter.com" ||
               host == "www.twitter.com" || host == "mobile.twitter.com";
    }
};
Target target(string url) {
    require(url.size() < 4096 && url.starts_with("https://") &&
                std::none_of(url.begin(), url.end(),
                             [](unsigned char c) { return c <= 32 || c == 127 || c == '\\'; }),
            "只支持公开 HTTPS 网页");
    url.resize(std::min(url.size(), url.find('#')));
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
    require(parsed &&
                curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) == CURLUE_OK,
            "网页地址无效");
    auto part = [&](CURLUPart key) {
        char* raw = nullptr;
        curl_url_get(parsed.get(), key, &raw, 0);
        std::unique_ptr<char, decltype(&curl_free)> value(raw, curl_free);
        return raw ? string(raw) : string{};
    };
    auto host = part(CURLUPART_HOST), port = part(CURLUPART_PORT);
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return std::tolower(c); });
    require((port.empty() || port == "443") && host.find('.') != string::npos &&
                host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == string::npos &&
                host.back() >= 'a' && !host.ends_with(".internal") && !host.ends_with(".local") &&
                !host.ends_with(".localhost") && !host.ends_with(".home.arpa"),
            "禁止非公开链接或端口");
    return {url, host, part(CURLUPART_PATH)};
}
Response download(const Http& send, Target& t) {
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + 20s;
    for (int i = 0; i <= 5; ++i) {
        auto left = std::chrono::ceil<std::chrono::seconds>(deadline - Clock::now()).count();
        require(left > 0 && !stopping, "网页请求超时或取消");
        Request req{t.url};
        req.publicWeb = true;
        req.timeout = long(left);
        req.headers = {"Accept: text/html,application/xhtml+xml,application/json,text/plain;q=0.9",
                       "Sec-Fetch-Dest: document", "Sec-Fetch-Mode: navigate"};
        auto r = send(req);
        if (r.redirect.empty() || r.status < 300 || r.status >= 400) {
            require(r.status == 200, "网页 HTTP " + std::to_string(r.status));
            return r;
        }
        auto next = target(r.redirect);
        require(!t.chat() || next.chat(), "分享页跳转到其他网站，已停止");
        t = std::move(next);
    }
    throw Error("网页重定向过多");
}
string xmlString(xmlChar* value) {
    std::unique_ptr<xmlChar, xmlFreeFunc> owned(value, xmlFree);
    return value ? reinterpret_cast<const char*>(value) : "";
}
string attr(xmlNode* node, const char* key) {
    return xmlString(xmlGetProp(node, BAD_CAST key));
}
string_view tag(xmlNode* node) {
    return reinterpret_cast<const char*>(node->name);
}
bool skip(string_view name) {
    return name == "style" || name == "script" || name == "nav" || name == "footer" || name == "aside" ||
           name == "svg" || name == "form" || name == "template" || name == "noscript" ||
           name == "button" || name == "iframe";
}
void newline(string& out) {
    if (!out.empty() && out.back() != '\n')
        out += '\n';
}
void render(xmlNode* node, const string& url, string& out, bool pre = false) {
    require(out.size() <= 4 * MiB, "网页正文过长");
    if (node->type == XML_TEXT_NODE && node->content) {
        for (unsigned char c : string_view(reinterpret_cast<const char*>(node->content))) {
            if (pre || !std::isspace(c))
                out += char(c);
            else if (!out.empty() && out.back() != ' ' && out.back() != '\n')
                out += ' ';
        }
        return;
    }
    if (node->type != XML_ELEMENT_NODE || skip(tag(node)) || xmlHasProp(node, BAD_CAST "hidden"))
        return;
    auto name = tag(node);
    bool heading = name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
    bool block = heading || name == "p" || name == "div" || name == "br" || name == "li" ||
                 name == "section" || name == "pre" || name == "blockquote" || name == "tr";
    if (block)
        newline(out);
    if (heading)
        out += string(name[1] - '0', '#') + " ";
    if (name == "li")
        out += "- ";
    if (name == "blockquote" && attr(node, "class") != "twitter-tweet")
        out += "> ";
    if (name == "pre")
        out += "```\n";
    if (name == "img")
        out += attr(node, "alt");
    string link;
    if (name == "a") {
        auto href = attr(node, "href");
        if (!href.empty() && href.front() != '#' && href.size() < 4096)
            link = xmlString(xmlBuildURI(BAD_CAST href.c_str(), BAD_CAST url.c_str()));
        if (!link.starts_with("https://") && !link.starts_with("http://"))
            link.clear();
        if (!link.empty())
            out += '[';
    }
    for (auto* child = node->children; child; child = child->next)
        render(child, url, out, pre || name == "pre");
    if (!link.empty())
        out += "](" + link + ")";
    if (name == "pre") {
        newline(out);
        out += "```";
    }
    if (name == "td" || name == "th")
        out += " | ";
    if (block)
        newline(out);
}
void turn(string& out, const string& role, const string& body) {
    if ((role == "user" || role == "assistant") && !body.empty())
        out += (role == "user" ? "\n## User\n\n" : "\n## Assistant\n\n") + body + "\n";
}
// Read only the visible transcript, never the surrounding bootstrap/session data.
string transcript(xmlNode* script) {
    auto raw = xmlString(xmlNodeGetContent(script));
    auto data = J::parse(
        raw,
        [](int depth, J::parse_event_t, J&) {
            require(depth < 100, "网页 JSON 嵌套过深");
            return true;
        },
        false);
    string result;
    if (data.contains("conversationState") && data["conversationState"].contains("messages")) {
        for (auto& msg : data["conversationState"]["messages"])
            if (msg.contains("content") && msg["content"].is_string())
                turn(result, text(msg, "role"), text(msg, "content"));
    }
    return result;
}
struct Html {
    string title, messages, dom;
    xmlNode *body = nullptr, *main = nullptr, *article = nullptr, *wechat = nullptr;
    size_t articles = 0;
    void visit(xmlNode* node, const Target& t) {
        if (!node || node->type != XML_ELEMENT_NODE)
            return;
        auto name = tag(node);
        if (name == "title" && title.empty())
            title = head(xmlString(xmlNodeGetContent(node)), 500);
        if (t.chat() && name == "script" && attr(node, "id") == "__WEB_MOBILE_DATA__")
            messages = transcript(node);
        if (skip(name))
            return;
        if (name == "body")
            body = node;
        if (name == "main" && !main)
            main = node;
        if (name == "article") {
            article = node;
            ++articles;
        }
        if (t.host == "mp.weixin.qq.com") {
            auto key = attr(node, "id");
            if (key == "js_content")
                wechat = node;
            if (key == "activity-name")
                title = head(xmlString(xmlNodeGetContent(node)), 500);
        }
        if (t.chat() && xmlHasProp(node, BAD_CAST "data-message-author-role")) {
            string content;
            render(node, t.url, content);
            turn(dom, attr(node, "data-message-author-role"), content);
            return;
        }
        for (auto* child = node->children; child; child = child->next)
            visit(child, t);
    }
    string extract(const Target& t, const string& html) {
        std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
            htmlReadMemory(html.data(), int(html.size()), nullptr, "UTF-8",
                           HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
                               HTML_PARSE_RECOVER),
            xmlFreeDoc);
        if (!doc)
            return {};
        visit(xmlDocGetRootElement(doc.get()), t);
        if (t.chat())
            return messages.empty() ? dom : messages;
        if (t.host == "mp.weixin.qq.com" && !wechat)
            throw Error("未获得公众号正文，页面可能需要验证或已失效");
        auto* root = wechat ? wechat : articles == 1 ? article : main ? main : body;
        string out;
        if (root)
            render(root, t.url, out);
        return out;
    }
};
bool readable(const string& body) {
    if (body.find_first_not_of(" \r\n\t") == string::npos)
        return false;
    auto start = head(body, 1200);
    std::transform(start.begin(), start.end(), start.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    for (auto marker : {"enable javascript", "just a moment...", "verify you are human", "访问环境异常"})
        if (start.find(marker) != string::npos)
            return false;
    return true;
}
} // namespace

J WebReader::fetch(const string& url) {
    auto t = target(url);
    for (auto& page : pages)
        if (page.url == t.url)
            return slice(page, 0);
    Page page{id(), t.url, {}, {}, "local"};
    if (t.x()) {
        static const std::regex post(R"(^/([a-zA-Z0-9_]{1,30}|i/web)/status/([0-9]{1,20})/?$)");
        std::smatch match;
        require(std::regex_match(t.path, match, post), "请提供公开 X 单帖链接");
        auto user = match[1] == "i/web" ? "i" : match[1].str();
        auto canonical = "https://x.com/" + user + "/status/" + match[2].str();
        auto api = target("https://publish.x.com/oembed?url=" + quote(canonical) + "&omit_script=true");
        auto data = checkedJson(download(send, api));
        page.title = head(text(data, "author_name"), 500);
        page.body = Html{}.extract(t, text(data, "html"));
        page.provider = "x_oembed";
        require(!page.body.empty(), "未获得公开 X 帖子正文");
    } else {
        require(!t.chat() || t.path.starts_with("/share/"), "请提供公开 ChatGPT 分享链接");
        auto r = download(send, t);
        if (t.chat()) {
            page.provider = "chatgpt";
        } else if (r.contentType.starts_with("text/plain") || r.contentType.starts_with("text/markdown") ||
                   r.contentType.starts_with("application/json")) {
            page.body = std::move(r.body);
        } else {
            require(r.contentType.empty() || r.contentType.starts_with("text/html") ||
                        r.contentType.starts_with("application/xhtml+xml"),
                    "此链接不是可阅读的网页");
        }
        if (page.body.empty()) {
            Html html;
            page.body = html.extract(t, r.body);
            page.title = html.title;
        }
        if (t.chat()) {
            require(!page.body.empty(), "未得到公开对话，链接可能已失效或需要登录。请粘贴对话正文");
        } else if (!readable(page.body)) {
            require(fallback && t.url == page.url && !t.x() && t.host != "mp.weixin.qq.com" &&
                        t.url.find('?') == string::npos && !stopping,
                    "未获得正文，可能需要登录或浏览器渲染。请粘贴正文");
            auto data = fallback(t.url);
            page.title = head(text(data, "title"), 500);
            page.body = text(data, "content");
            page.provider = "deepseek";
            require(readable(page.body), "后备抓取未得到可读正文");
        }
    }
    pages.push_back(std::move(page));
    return slice(pages.back(), 0);
}
J WebReader::slice(const Page& page, size_t offset) {
    require(offset < page.body.size() && (static_cast<unsigned char>(page.body[offset]) & 0xc0) != 0x80,
            "网页偏移无效，请使用 next_offset");
    auto chunk = head(string_view(page.body).substr(offset), 16000);
    size_t next = offset + chunk.size();
    return {{"handle", page.handle},
            {"url", page.url},
            {"title", page.title},
            {"provider", page.provider},
            {"content", chunk},
            {"total_bytes", page.body.size()},
            {"truncated", next < page.body.size()},
            {"next_offset", next}};
}
J WebReader::read(const string& handle, size_t offset) const {
    for (auto& page : pages)
        if (page.handle == handle)
            return slice(page, offset);
    throw Error("本轮网页不存在，请重新读取");
}
} // namespace mpa
