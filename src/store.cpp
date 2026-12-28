#include "store.hpp"
#include "latex.hpp"
#include <sqlite3.h>

namespace mpa {
using std::to_string;
Store::Store(const string& path) {
    if (sqlite3_open_v2(path.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        throw Error("无法打开本地状态库");
    }
    sqlite3_busy_timeout(db, 3000);
    constexpr auto schema = R"sql(
    PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA secure_delete=ON; PRAGMA cache_size=-2048;
    CREATE TABLE IF NOT EXISTS kv(k TEXT PRIMARY KEY,v TEXT NOT NULL);
    CREATE TABLE IF NOT EXISTS soul_versions(id INTEGER PRIMARY KEY,at INTEGER NOT NULL,traits TEXT NOT NULL,evidence TEXT NOT NULL,kind TEXT NOT NULL);
    CREATE TABLE IF NOT EXISTS archive(scope TEXT NOT NULL,ref TEXT NOT NULL,body TEXT NOT NULL,PRIMARY KEY(scope,ref));
    CREATE TABLE IF NOT EXISTS usage(day TEXT,model TEXT,calls INTEGER,input INTEGER,output INTEGER,PRIMARY KEY(day,model));
    CREATE TABLE IF NOT EXISTS inbox(id TEXT PRIMARY KEY,body TEXT NOT NULL,received INTEGER,state TEXT DEFAULT 'new');
    CREATE INDEX IF NOT EXISTS incoming ON inbox(state,received);
    CREATE TABLE IF NOT EXISTS turns(seq INTEGER PRIMARY KEY,request TEXT UNIQUE,question TEXT,answer TEXT,at INTEGER);
    CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY,body TEXT,due INTEGER,period INTEGER,enabled INTEGER DEFAULT 1);
    CREATE TABLE IF NOT EXISTS outbox(id TEXT PRIMARY KEY,body TEXT,due INTEGER,expires INTEGER,state TEXT,reason TEXT DEFAULT '',attempts INTEGER DEFAULT 0,updated INTEGER);
    CREATE INDEX IF NOT EXISTS outgoing ON outbox(state,due);
    CREATE TABLE IF NOT EXISTS approvals(id TEXT PRIMARY KEY,unit TEXT,action TEXT,expires INTEGER,state TEXT);
    )sql";
    if (sqlite3_exec(db, schema, nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        throw Error("初始化状态库失败");
    }
}
Store::~Store() {
    sqlite3_close(db);
}
Rows Store::sql(const string& query, const Row& args) {
    std::lock_guard lock(mutex);
    sqlite3_stmt* raw = nullptr;
    auto check = [&](int rc) {
        if (rc != SQLITE_OK)
            throw Error(string("SQLite: ") + sqlite3_errstr(rc));
    };
    check(sqlite3_prepare_v2(db, query.c_str(), -1, &raw, nullptr));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    require(sqlite3_bind_parameter_count(raw) == int(args.size()), "SQL 参数错误");
    int n = 1;
    for (auto& v : args)
        check(sqlite3_bind_text(raw, n++, v.data(), int(v.size()), SQLITE_TRANSIENT));
    Rows result;
    int rc;
    while ((rc = sqlite3_step(raw)) == SQLITE_ROW) {
        Row row;
        for (int i = 0; i < sqlite3_column_count(raw); i++) {
            auto* s = sqlite3_column_text(raw, i);
            row.emplace_back(s ? reinterpret_cast<const char*>(s) : "", sqlite3_column_bytes(raw, i));
        }
        result.push_back(std::move(row));
    }
    if (rc != SQLITE_DONE)
        check(rc);
    return result;
}
void Store::atomic(const std::function<void()>& fn) {
    std::lock_guard lock(mutex);
    sql("BEGIN IMMEDIATE");
    try {
        fn();
        sql("COMMIT");
    } catch (...) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}
string Store::get(const string& k) {
    auto r = sql("SELECT v FROM kv WHERE k=?", {k});
    return r.empty() ? "" : r.front()[0];
}
void Store::put(const string& k, const string& v) {
    sql("INSERT OR REPLACE INTO kv VALUES(?,?)", {k, v});
}
string Store::secret(const string& k) {
    auto s = get(k);
    return s.empty() ? "" : unseal(s);
}
void Store::saveSecret(const string& k, const string& v) {
    put(k, seal(v));
}
void Store::recover() {
    // Never retry an interrupted send blindly: the remote may already have accepted it.
    sql("UPDATE outbox SET state='unknown',reason='interrupted' WHERE state='sending'");
    sql("UPDATE approvals SET state='unknown' WHERE state='executing'");
}
void Store::setContext(const string& token, Time at) {
    if (token.empty())
        return;
    if (secret("context") != token) {
        saveSecret("context", token);
        put("used", "0");
    }
    put("seen", to_string(at));
}
void Store::accept(const J& batch, Time at) {
    atomic([&] {
        const auto owner = get("owner");
        require(!owner.empty(), "未绑定微信用户");
        for (auto& m : batch.value("msgs", J::array())) {
            if (!m.is_object() || text(m, "from_user_id") != owner || text(m, "message_type") == "2")
                continue;
            auto key = text(m, "message_id");
            if (key.empty() || key == "0")
                key = text(m, "seq");
            if (key.empty())
                key = url64(sha256(dump(m)));
            if (!sql("SELECT 1 FROM inbox WHERE id=?", {key}).empty())
                continue;
            setContext(text(m, "context_token"), at);
            auto items = m.value("item_list", J::array());
            if (!items.is_array() || items.empty())
                continue;
            sql("INSERT INTO inbox(id,body,received) VALUES(?,?,?)",
                {key, seal(dump(items)), to_string(at)});
        }
        auto cursor = text(batch, "get_updates_buf");
        if (!cursor.empty())
            put("cursor", cursor);
    });
}
void Store::queue(const string& key, const string& body, Time due, Time ttl) {
    require(!body.empty() && ttl > 0, "空消息或有效期错误");
    sql("INSERT OR IGNORE INTO outbox(id,body,due,expires,state,updated) VALUES(?,?,?,?,'pending',?)",
        {key, body, to_string(due), to_string(due + ttl), to_string(due)});
}
void Store::schedule(const string& key, const string& body, Time due, int repeat) {
    require(!body.empty() && body.size() <= 1500 && (repeat == 0 || repeat == 86400 || repeat == 604800),
            "提醒内容或周期无效");
    sql("INSERT OR IGNORE INTO jobs(id,body,due,period) VALUES(?,?,?,?)",
        {key, body, to_string(due), to_string(repeat)});
}
void Store::tick(Time at) {
    atomic([&] {
        const string t = to_string(at);
        for (auto& r :
             sql("SELECT id,body,due,period FROM jobs WHERE enabled=1 AND due<=? ORDER BY due LIMIT 50",
                 {t})) {
            Time due = std::stoll(r[2]), period = std::stoll(r[3]);
            if (period)
                due += (at - due) / period * period;
            queue("alarm-" + r[0] + "-" + to_string(due), "⏰ " + r[1], due);
            sql("UPDATE jobs SET due=?,enabled=? WHERE id=?",
                {to_string(due + period), period ? "1" : "0", r[0]});
        }
        sql("UPDATE outbox SET state='expired',updated=? WHERE state='pending' AND expires<=?", {t, t});
        sql("UPDATE approvals SET state='expired' WHERE state='pending' AND expires<=?", {t});
    });
}
std::optional<Send> Store::claim(Time at) {
    std::optional<Send> result;
    atomic([&] {
        auto t = to_string(at);
        auto rows = sql("SELECT id,body FROM outbox WHERE state='pending' AND due<=? AND expires>? ORDER "
                        "BY due,rowid LIMIT 1",
                        {t, t});
        if (rows.empty())
            return;
        const auto& r = rows[0];
        auto val = [&](string k) {
            auto s = get(k);
            return s.empty() ? 0LL : std::stoll(s);
        };
        result = Send{r[0], r[1], secret("context"), val("seen"), int(val("used"))};
        sql("UPDATE outbox SET state='sending',updated=?,attempts=attempts+1 WHERE id=?", {t, r[0]});
    });
    return result;
}
void Store::finish(const Send& s, const string& state, const string& why, Time at) {
    atomic([&] {
        auto changed = sql("UPDATE outbox SET state=?,reason=?,due=?,updated=? WHERE id=? AND "
                           "state='sending' RETURNING id",
                           {state, why, to_string(at + 30), to_string(at), s.id});
        require(!changed.empty(), "投递状态冲突");
        // Keep later parts behind a reply waiting for a fresh context or retry.
        if (state == "pending" && s.id.starts_with("reply-") && (s.id.ends_with('t') || s.id.ends_with('i')))
            sql("UPDATE outbox SET due=? WHERE state='pending' AND substr(id,1,length(id)-2)=? AND due<?",
                {to_string(at + 30), s.id.substr(0, s.id.size() - 2), to_string(at + 30)});
        if (state == "accepted") {
            sql("UPDATE outbox SET body='' WHERE id=?", {s.id});
            if (s.token == secret("context"))
                put("used", to_string(s.used + 1));
        }
    });
}
void Store::complete(const string& key, const string& question, const string& answer, Time at,
                     bool failed) {
    atomic([&] {
        sql("INSERT OR IGNORE INTO turns(request,question,answer,at) VALUES(?,?,?,?)",
            {key, head(question, 12000), head(answer, 18000), to_string(at)});
        int i = 0;
        for (auto& part : splitReply(answer))
            queue("reply-" + key + "-" + to_string(i++) + (part.formula ? "i" : "t"), part.body, at);
        // Keep the sanitized failure in turns, not the temporary CDN URL and key.
        sql("UPDATE inbox SET state=?,body='' WHERE id=?", {failed ? "failed" : "done", key});
    });
}
} // namespace mpa
