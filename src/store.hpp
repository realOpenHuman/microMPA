#pragma once
#include "base.hpp"
struct sqlite3;
namespace mpa {
using Row = vector<string>;
using Rows = vector<Row>;
struct Send {
    string id, body, token;
    Time seen;
    int used;
};
class Store {
    sqlite3* db = nullptr;
    std::recursive_mutex mutex;

  public:
    explicit Store(const string& file);
    Store(const Store&) = delete;
    ~Store();
    Rows sql(const string& statement, const Row& params = {});
    void atomic(const std::function<void()>& fn);
    string get(const string& name);
    void put(const string& name, const string& value);
    string secret(const string& name);
    void saveSecret(const string& name, const string& value);
    void recover();
    void accept(const J& batch, Time at);
    void setContext(const string& token, Time at);
    void queue(const string& key, const string& body, Time due, Time ttl = 3600);
    void schedule(const string& key, const string& body, Time due, int repeat);
    void tick(Time at);
    std::optional<Send> claim(Time at);
    void finish(const Send& s, const string& state, const string& reason, Time at);
    void complete(const string& key, const string& question, const string& answer, Time at,
                  bool failed = false);
};
} // namespace mpa
