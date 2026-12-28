#pragma once
#include "base.hpp"
namespace mpa {
struct ReplyPart {
    string body;
    bool formula;
};
vector<ReplyPart> splitReply(string_view answer);
string renderFormula(const string& source);
} // namespace mpa
