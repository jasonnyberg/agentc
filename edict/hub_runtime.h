// Root-managed service mode is independent of REPL and intern sessions.
#pragma once
#include <string>

namespace agentc::edict::hub {
int runHub(const std::string& directory, const std::string& rootFile);
int runHubClient(const std::string& directory, const char* reader);
int runChild();
} // namespace agentc::edict::hub
