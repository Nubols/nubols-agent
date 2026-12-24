#pragma once

#include "remote/event_source.hpp"
#include "remote/provider_protocol.hpp"
#include "util/json.hpp"

#include <atomic>
#include <memory>
#include <string>

using json = nebula::Json;

// A short-lived token from the Azure CLI or the Google Cloud CLI, or "" when it gives none.
std::string cloud_cli_token(const std::string& type, const std::atomic<bool>* stop_flag);

std::string effective_provider_for_session(const std::string& session_name);

ProviderProtocol effective_protocol_for_session(const std::string& session_name, const std::string& provider, const std::string& url);

std::unique_ptr<EventSource> make_provider_source(const std::string& provider, const std::string& url, const json& request,
                                                  std::atomic<bool>* stop_flag);
