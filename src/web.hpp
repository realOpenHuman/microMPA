#pragma once
#include "base.hpp"

namespace mpa {
// One instance per answer. No page text, credentials or handles survive the turn.
class WebReader {
    struct Page {
        string handle, url, title, body, provider;
    };
    Http send;
    std::function<J(const string&)> fallback;
    vector<Page> pages;
    static J slice(const Page& page, size_t offset);

  public:
    explicit WebReader(Http h, std::function<J(const string&)> remote = {})
        : send(std::move(h)), fallback(std::move(remote)) {}
    J fetch(const string& url);
    J read(const string& handle, size_t offset) const;
};
} // namespace mpa
