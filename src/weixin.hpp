#pragma once
#include "store.hpp"
namespace mpa {
class Weixin {
    Store& db;
    Http send;
    J uploadPart(const string& user, string bytes, const string& name = {});
    J backupPart(const string& user, Time at);
    J call(string path, J payload, const string& base = {}, bool auth = true, bool get = false);

  public:
    explicit Weixin(Store& s, Http h = http) : db(s), send(std::move(h)) {}
    void login();
    void poll();
    bool deliver(Time at);
    // Only random file names are used on disk. Display names are never opened as paths.
    string download(const J& item, const string& handle, bool image);
};
string trustedBase(string url);
} // namespace mpa
