#pragma once
#include "store.hpp"
namespace mpa {
inline constexpr auto luna = "gpt-6-luna";
inline constexpr auto astra = "gpt-6.3-astra";
struct Generation {
    string answer;
    J output = J::array();
};
using Model = std::function<Generation(const string&, const string&, const J&, const J&)>;
class Codex {
    Store& db;
    Http send;
    J exchange(const J& fields);
    J credentials();

  public:
    explicit Codex(Store& s, Http h = http) : db(s), send(std::move(h)) {}
    void login();
    Generation generate(const string& model, const string& instructions, const J& input, const J& tools);
};
} // namespace mpa
