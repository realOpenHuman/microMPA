#pragma once
#include "base.hpp"
namespace mpa {
extern fs::path executable;
J inspect(const J& request);
J fileWorker(const J& request);
int runProcess(const fs::path& program, const vector<string>& args, int seconds);
string contentImage(const string& path);
} // namespace mpa
