#pragma once
#include "codex.hpp"
#include "weixin.hpp"
namespace mpa {
class Agent {
    Store& db;
    Model generate;
    Http send;
    Weixin& wx;
    J invoke(const string& request, const string& name, const J& arguments);

  public:
    Agent(Store& state, Weixin& weixin, Model model, Http h = http)
        : db(state), generate(std::move(model)), send(std::move(h)), wx(weixin) {}
    bool smartRoutingEnabled() const { return db.get("smart_routing") != "disabled"; }
    string answer(const string& key, const string& question, const J& images = J::array());
    bool processOne();
    bool dream();
    bool learnStyle();
};
J systemStatus();
void approve(Store& db, const string& key, bool confirm);
void run(Store& db, Weixin& wx, Agent& agent);
} // namespace mpa
