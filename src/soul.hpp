#pragma once
#include "codex.hpp"
namespace mpa {
bool consolidateMemory(Store& db, const Model& generate);
// SQLite holds the authoritative version. SOUL.md is its portable, human-readable projection.
class Soul {
    Store& db;
    void save(const J& traits, const J& evidence, const string& kind);

  public:
    explicit Soul(Store& store) : db(store) {}
    J traits();
    string describe();
    void publish();
    void restore(const string& version);
    bool learn(const Model& generate);
};
} // namespace mpa
