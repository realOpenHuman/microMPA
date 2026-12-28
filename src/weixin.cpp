#include "weixin.hpp"
#include "latex.hpp"
#include <openssl/evp.h>
#include <charconv>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>

namespace mpa {
namespace {
const string origin = "https://ilinkai.weixin.qq.com";
const string cdn = "https://novac2c.cdn.weixin.qq.com/c2c/";
string err(const J& j) {
    for (auto k : {"ret", "errcode"})
        if (j.contains(k)) {
            auto code = text(j, k);
            if (code != "0")
                return code.empty() ? "invalid" : head(code, 10);
        }
    return {};
}
void ok(const J& j) {
    auto e = err(j);
    require(e.empty(), "iLink 错误 " + e);
}
string mediaKey(const J& item) {
    string k = text(item, "aeskey");
    if (k.empty())
        k = decode64(text(item.at("media"), "aes_key"));
    if (k.size() == 32) {
        string bin;
        for (size_t i = 0; i < 32; i += 2) {
            unsigned b = 0;
            auto v = std::from_chars(k.data() + i, k.data() + i + 2, b, 16);
            require(v.ptr == k.data() + i + 2, "附件密钥格式错误");
            bin += char(b);
        }
        return bin;
    }
    require(k.empty() || k.size() == 16, "附件密钥长度错误");
    return k;
}
string hex(string_view data) {
    string out;
    constexpr char alphabet[] = "0123456789abcdef";
    for (unsigned char c : data) {
        out += alphabet[c >> 4];
        out += alphabet[c & 15];
    }
    return out;
}
} // namespace
string trustedBase(string url) {
    if (url.ends_with('/'))
        url.pop_back();
    if (!url.starts_with("https://"))
        url = "https://" + url;
    auto host = url.substr(8);
    require(host.ends_with(".weixin.qq.com") &&
                host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == string::npos,
            "拒绝未知微信服务器");
    return url;
}
J Weixin::call(string path, J body, const string& base, bool auth, bool get) {
    string server = base.empty() ? db.get("wx_base") : base;
    if (server.empty())
        server = origin;
    auto bytes = randomBytes(4);
    std::uint32_t uin;
    std::memcpy(&uin, bytes.data(), 4);
    Request r{trustedBase(server) + "/ilink/bot/" + path};
    r.headers = {"Content-Type: application/json", "AuthorizationType: ilink_bot_token",
                 "iLink-App-Id: bot", "iLink-App-ClientVersion: 132102",
                 "X-WECHAT-UIN: " + base64(std::to_string(uin))};
    if (auth) {
        auto token = db.secret("wx_token");
        checkHeader(token);
        r.headers.push_back("Authorization: Bearer " + token);
        body["base_info"] = {{"channel_version", "2.4.6"}, {"bot_agent", "microMPA/0.1 (C++)"}};
    }
    if (!get)
        r.body = dump(body);
    if (path == "sendmessage" || path == "getconfig")
        r.timeout = 15;
    return checkedJson(send(r));
}
void Weixin::login() {
    auto j = call("get_bot_qrcode?bot_type=3", {{"local_token_list", J::array()}}, origin, false);
    ok(j);
    auto qr = text(j, "qrcode");
    require(!qr.empty(), "缺少微信二维码");
    std::cout << "使用单独的测试机器人扫码，避免影响已有绑定。请用微信扫描：\n";
    printQR(text(j, "qrcode_img_content", qr));
    string base = origin, code;
    auto until = now() + 240;
    while (!stopping && now() < until) {
        auto path = "get_qrcode_status?qrcode=" + quote(qr);
        if (!code.empty())
            path += "&verify_code=" + quote(code);
        try {
            j = call(path, J::object(), base, false, true);
        } catch (const TransportError&) {
            std::this_thread::sleep_for(2s);
            continue;
        }
        ok(j);
        auto state = text(j, "status");
        if (state == "confirmed") {
            string token = text(j, "bot_token"), owner = text(j, "ilink_user_id"),
                   bot = text(j, "ilink_bot_id");
            checkHeader(token);
            require(!owner.empty() && !bot.empty(), "登录缺少用户或机器人 ID，拒绝自动绑定");
            require(db.get("owner").empty() || (db.get("owner") == owner && db.get("bot") == bot),
                    "已有其他身份，请使用单独的数据目录");
            string service = text(j, "baseurl");
            if (service.empty())
                service = base;
            db.atomic([&] {
                db.put("owner", owner);
                db.put("bot", bot);
                db.put("wx_base", trustedBase(service));
                db.saveSecret("wx_token", token);
            });
            log("微信登录完成，仅接收扫码者的私聊");
            return;
        }
        if (state == "scaned_but_redirect")
            base = trustedBase(text(j, "redirect_host"));
        if (state == "need_verifycode") {
            std::cout << "微信验证码：" << std::flush;
            require(bool(std::getline(std::cin, code)), "未输入验证码");
        }
        if (state == "expired" || state == "verify_code_blocked" || state == "binded_redirect")
            throw Error("二维码过期、受限或已有绑定，请确认账号并重新登录");
        std::this_thread::sleep_for(1s);
    }
    throw Error("等待扫码超时");
}
void Weixin::poll() {
    auto j = call("getupdates", {{"get_updates_buf", db.get("cursor")}});
    ok(j);
    db.accept(j, now());
}
// Only the operator-installed weekly job can use this path. Neither a model nor
// an inbound message may specify a path, recipient, upload host or encryption key.
J Weixin::backupPart(const string& user, Time at) {
    const auto name = "mpa-" + localTime(at).substr(0, 10) + ".tar.gz";
    const fs::path dir = "backups", path = dir / name, ready = dir / (name + ".ready");
    require(!fs::is_symlink(dir) && !fs::is_symlink(path) && !fs::is_symlink(ready) &&
                fs::is_regular_file(path) && fs::is_regular_file(ready),
            "未找到当天的备份包和完成标记，请检查生成任务");
    const auto size = fs::file_size(path);
    const bool upload = db.get("backup_delivery") == "weixin_file";
    require(size > 128 && fs::file_size(ready) < 512, "备份为空或完成标记异常");
    require(!upload || size <= 48 * MiB, "备份超过 48 MiB 的微信投递上限");
    std::ifstream src(path, std::ios::binary), marker(ready);
    string bytes, expected, filename;
    if (upload)
        bytes.reserve(size + 16);
    marker >> expected >> filename;
    require(src && marker && filename == name && expected.size() == 64, "备份标记无效");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(hash && EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) == 1, "校验初始化失败");
    char buf[65536];
    std::uintmax_t seen = 0;
    while (src) {
        src.read(buf, sizeof buf);
        const auto n = static_cast<size_t>(src.gcount());
        if (!seen)
            require(string_view(buf, n).starts_with("\x1f\x8b\x08"), "不是 gzip 备份包");
        seen += n;
        require(seen <= size && EVP_DigestUpdate(hash.get(), buf, n) == 1, "备份读取异常");
        if (upload)
            bytes.append(buf, n);
    }
    string actual(32, '\0');
    require(src.eof() && seen == size &&
                EVP_DigestFinal_ex(hash.get(), reinterpret_cast<unsigned char*>(actual.data()), nullptr) ==
                    1 &&
                expected == hex(actual),
            "当日备份 SHA-256 校验失败");
    if (!upload) {
        const string message =
            "本周备份已保存在 VPS，SHA-256 校验通过：" + name + "。文件未加密，未通过微信发送附件。";
        return {{"type", 1}, {"text_item", {{"text", message}}}};
    }
    return uploadPart(user, std::move(bytes), name);
}
J Weixin::uploadPart(const string& user, string bytes, const string& name) {
    const bool image = name.empty();
    const auto size = bytes.size();
    string digest(16, '\0');
    require(EVP_Digest(bytes.data(), bytes.size(), reinterpret_cast<unsigned char*>(digest.data()), nullptr,
                       EVP_md5(), nullptr) == 1,
            "微信上传摘要生成失败");
    // iLink transport encoding is mandatory and independent of the archive format.
    auto key = randomBytes(16), filekey = hex(randomBytes(16));
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> crypt(EVP_CIPHER_CTX_new(),
                                                                          EVP_CIPHER_CTX_free);
    require(crypt && EVP_EncryptInit_ex(crypt.get(), EVP_aes_128_ecb(), nullptr,
                                        reinterpret_cast<const unsigned char*>(key.data()), nullptr) == 1,
            "初始化微信传输失败");
    bytes.resize(size + 16);
    auto* data = reinterpret_cast<unsigned char*>(bytes.data());
    int n = 0, last = 0;
    require(EVP_EncryptUpdate(crypt.get(), data, &n, data, int(size)) == 1 &&
                EVP_EncryptFinal_ex(crypt.get(), data + n, &last) == 1,
            "微信传输编码失败");
    bytes.resize(n + last);
    J ticket = call("getuploadurl", {{"filekey", filekey},
                                     {"media_type", image ? 1 : 3},
                                     {"to_user_id", user},
                                     {"rawsize", size},
                                     {"rawfilemd5", hex(digest)},
                                     {"filesize", bytes.size()},
                                     {"no_need_thumb", true},
                                     {"aeskey", hex(key)}});
    ok(ticket);
    string target = text(ticket, "upload_full_url"), param = text(ticket, "upload_param");
    if (!target.starts_with(cdn + "upload?") && !param.empty())
        target = cdn + "upload?encrypted_query_param=" + quote(param) + "&filekey=" + quote(filekey);
    require(target.starts_with(cdn + "upload?"), "微信未提供可信上传地址");
    const auto encryptedSize = bytes.size();
    log("media CDN start bytes=" + std::to_string(encryptedSize));
    auto response =
        send({target, std::move(bytes), {"Content-Type: application/octet-stream"}, 600, 65536});
    require(response.status == 200 && !response.cdnParam.empty(), "微信附件上传未确认");
    J media = {
        {"encrypt_query_param", response.cdnParam}, {"aes_key", base64(hex(key))}, {"encrypt_type", 1}};
    if (image)
        return {{"type", 2}, {"image_item", {{"media", media}, {"mid_size", encryptedSize}}}};
    return {{"type", 4},
            {"file_item", {{"file_name", name}, {"len", std::to_string(size)}, {"media", media}}}};
}
bool Weixin::deliver(Time at) {
    auto claim = db.claim(at);
    if (!claim)
        return false;
    auto& s = *claim;
    auto finish = [&](const string& state, const string& why) {
        db.finish(s, state, why, at);
        log("delivery " + head(url64(sha256(s.id)), 10) + " " + state + " " + why);
        return true;
    };
    if (s.token.empty())
        return finish("pending", "missing_context");
    const auto user = db.get("owner");
    require(!user.empty(), "缺少收件人");
    if (at - s.seen >= 60 || s.used >= 8) {
        try {
            auto data = call("getconfig", {{"ilink_user_id", user}, {"context_token", s.token}});
            ok(data);
            auto fresh = text(data, "context_token");
            if (!fresh.empty() && fresh != s.token) {
                db.atomic([&] {
                    if (db.secret("context") == s.token)
                        db.setContext(fresh, at);
                });
            }
        } catch (const Error&) {
            log("微信会话刷新未成功，尝试已有会话");
        }
        db.atomic([&] {
            s.token = db.secret("context");
            s.used = std::stoi(db.get("used"));
        });
    }
    if (s.used >= 8)
        return finish("pending", "local_budget");
    J part = {{"type", 1}, {"text_item", {{"text", s.body}}}};
    const auto backupId = db.get("backup_job");
    const bool backup = !backupId.empty() && s.id.starts_with("alarm-" + backupId + "-");
    bool warning = false;
    if (s.id.starts_with("reply-") && s.id.ends_with('i')) {
        string png;
        try {
            png = renderFormula(s.body);
        } catch (const std::exception&) {
            log("公式渲染失败，改发原文");
        }
        if (!png.empty()) {
            try {
                part = uploadPart(user, std::move(png));
            } catch (const std::exception&) {
                log("公式图片上传失败，改发原文");
            }
        }
    } else if (backup) {
        try {
            try {
                part = backupPart(user, at);
            } catch (const TransportError&) {
                // Only retry preparation, with a new ticket. Never replay sendmessage.
                if (stopping)
                    throw;
                log("backup transport failed; retrying preparation once");
                for (int i = 0; i < 20 && !stopping; ++i)
                    std::this_thread::sleep_for(100ms);
                if (stopping)
                    throw;
                part = backupPart(user, at);
            }
        } catch (const std::exception& ex) {
            warning = true;
            const string reason = dynamic_cast<const Error*>(&ex) ? ex.what() : "文件或网络异常";
            part["text_item"]["text"] = "本周备份检查或投递未完成：" + reason + "。";
        }
    }
    J message = {{"from_user_id", ""},
                 {"to_user_id", user},
                 {"client_id", "mpa-" + head(url64(sha256(s.id)), 22)},
                 {"message_type", 2},
                 {"message_state", 2},
                 {"item_list", J::array({part})},
                 {"context_token", s.token}};
    J data;
    try {
        data = call("sendmessage", {{"msg", message}});
    } catch (const std::exception&) {
        return finish("unknown", "no_confirmation");
    }
    auto result = err(data);
    if (result == "-2" || result == "-14")
        return finish("pending", result == "-2" ? "upstream_context" : "reauth_needed");
    if (!result.empty())
        return finish("failed", "ilink_" + result);
    if (!data.contains("ret") && !data.contains("errcode")) {
        if (backup)
            return finish("unknown", warning ? "backup_warning_unconfirmed"
                                      : part.at("type") == 4 ? "backup_file_unconfirmed"
                                                             : "backup_local_unconfirmed");
        return finish("unknown", data.empty() ? "empty_ack" : "missing_status");
    }
    if (!backup)
        return finish("accepted", "");
    return finish("accepted", warning                ? "backup_failed_warning_only"
                              : part.at("type") == 4 ? "backup_file"
                                                     : "backup_local_verified");
}
string Weixin::download(const J& item, const string& handle, bool image) {
    require(handle.size() <= 64 && !handle.empty() &&
                handle.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == string::npos,
            "无效附件编号");
    fs::create_directories("media");
    string file = "media/" + handle, partial = file + ".partial";
    if (fs::is_regular_file(file))
        return file;
    auto& m = item.at("media");
    auto query = text(m, "encrypt_query_param"), url = text(m, "full_url");
    const string fallback =
        query.empty() ? string{} : cdn + "download?encrypted_query_param=" + quote(query);
    if (!url.starts_with(cdn + "download?"))
        url = fallback;
    require(!url.empty(), "不支持的微信附件地址");
    auto key = mediaKey(item);
    require(image || !key.empty(), "附件缺少解密凭据");
    const size_t limit = (image ? 24 : 512) * MiB;
    auto length = text(item, "len");
    size_t expected = 0;
    if (!length.empty()) {
        auto parsed = std::from_chars(length.data(), length.data() + length.size(), expected);
        require(parsed.ec == std::errc{} && parsed.ptr == length.data() + length.size(),
                "附件长度字段无效");
        require(expected <= limit, "附件超过大小限制");
    }
    auto checksum = text(item, "md5");
    auto attempt = [&](const string& address) {
        std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(),
                                                                            EVP_CIPHER_CTX_free);
        if (!key.empty())
            require(ctx && EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_ecb(), nullptr,
                                              reinterpret_cast<const unsigned char*>(key.data()),
                                              nullptr) == 1,
                    "附件解密初始化失败");
        struct Cleanup {
            string p;
            ~Cleanup() {
                std::error_code ec;
                fs::remove(p, ec);
            }
        } cleanup{partial};
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        // The MD5 field is a compatibility check supplied by iLink, not an authentication mechanism.
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!checksum.empty())
            require(digest && EVP_DigestInit_ex(digest.get(), EVP_md5(), nullptr) == 1,
                    "附件校验初始化失败");
        size_t count = 0, next = 0;
        auto write = [&](const char* ptr, size_t bytes) {
            require(bytes <= limit - count, "附件超过大小限制");
            if (!checksum.empty())
                require(EVP_DigestUpdate(digest.get(), ptr, bytes) == 1, "附件校验失败");
            out.write(ptr, bytes);
            count += bytes;
        };
        Request request{address, {}, {"Accept-Encoding: identity"}, 600, limit + 16};
        request.sink = [&](string_view bytes) {
            if (count >= next) {
                require(fs::space("media").available > 1024 * MiB, "可用空间不足");
                next = count + 4 * MiB;
            }
            if (key.empty()) {
                write(bytes.data(), bytes.size());
                return;
            }
            vector<unsigned char> buf(bytes.size() + EVP_MAX_BLOCK_LENGTH);
            int n = 0;
            require(EVP_DecryptUpdate(ctx.get(), buf.data(), &n,
                                      reinterpret_cast<const unsigned char*>(bytes.data()),
                                      int(bytes.size())) == 1,
                    "附件解密失败");
            write(reinterpret_cast<char*>(buf.data()), n);
        };
        auto status = send(request).status;
        require(status == 200, "微信附件下载 HTTP " + std::to_string(status));
        if (!key.empty()) {
            unsigned char tail[EVP_MAX_BLOCK_LENGTH];
            int n = 0;
            require(EVP_DecryptFinal_ex(ctx.get(), tail, &n) == 1,
                    "微信附件解密未通过，可能是凭据不匹配或数据损坏");
            write(reinterpret_cast<char*>(tail), n);
        }
        out.close();
        require(count && (!expected || count == expected), "附件长度校验失败");
        if (!checksum.empty()) {
            unsigned char raw[16];
            unsigned n = 0;
            require(EVP_DigestFinal_ex(digest.get(), raw, &n) == 1 && n == 16, "附件校验失败");
            string result;
            constexpr char hex[] = "0123456789abcdef";
            for (auto b : raw) {
                result += hex[b >> 4];
                result += hex[b & 15];
            }
            for (char& c : checksum)
                if (c >= 'A' && c <= 'F')
                    c += 'a' - 'A';
            require(result == checksum, "附件 MD5 与微信提供的值不符");
        }
        fs::rename(partial, file);
    };
    try {
        attempt(url);
    } catch (const Error& e) {
        if (stopping || fallback.empty() || url == fallback || expected > 32 * MiB || !expected ||
            string_view(e.what()) == "可用空间不足")
            throw;
        log("微信附件主地址失败，使用备用地址重试一次");
        attempt(fallback);
    }
    return file;
}
} // namespace mpa
