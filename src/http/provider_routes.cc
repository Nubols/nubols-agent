// /providers: the providers the user added (remote/added_providers.hpp).
#include "agent/provider_factory.hpp"
#include "auth/api_key_store.hpp"
#include "http/http_server.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "platform/tls.hpp"
#include "remote/added_providers.hpp"
#include "remote/provider_discovery.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>

using nebula::http::set_cors;

namespace {

void reply(httplib::Response& res, const json& body, int status = 200) {
    set_cors(res);
    res.set_header("Cache-Control", "no-store");
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

json provider_json(const AddedProvider& provider) {
    json out = provider.to_json();
    out["base_url"] = provider.base_url();
    out["has_key"] = !stored_api_key(added_provider_key_id(provider.id)).empty();
    return out;
}

struct Answer {
    long status = 0;
    std::string body;
    std::string problem; // Set when nothing answered.
};

Answer ask(const AddedProvider& provider, const std::string& key, const std::string& url, const json* payload) {
    Answer answer;
    CURL* curl = curl_easy_init();
    if (!curl) {
        answer.problem = "Could not start the request.";
        return answer;
    }
    nebula::platform::configure_curl_tls(curl);
    struct curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json");
    const bool messages = provider.auth_type() == ProviderAuthType::AnthropicApiKey;
    if (messages)
        headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    if (!key.empty())
        headers = curl_slist_append(headers, ((messages ? "x-api-key: " : "Authorization: Bearer ") + key).c_str());
    std::string sent;
    if (payload) {
        sent = payload->dump();
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, sent.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* target) -> size_t {
            auto& body = *static_cast<std::string*>(target);
            if (body.size() + size * count > 8 * 1024 * 1024)
                return 0;
            body.append(data, size * count);
            return size * count;
        });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &answer.body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    // A local server may first load the model into memory.
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, payload ? 90000L : 10000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    const CURLcode code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &answer.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (code == CURLE_COULDNT_CONNECT || code == CURLE_COULDNT_RESOLVE_HOST)
        answer.problem = "Nothing answered at " + provider.base_url() + ". Check the address and that the server is running.";
    else if (code != CURLE_OK)
        answer.problem = std::string("The request failed: ") + curl_easy_strerror(code) + ".";
    return answer;
}

// The provider's own message, with the HTTP status.
std::string refusal(const Answer& answer) {
    const auto body = json::parse(answer.body, nullptr, false);
    std::string message;
    if (body.is_object() && body.contains("error")) {
        const auto& error = body["error"];
        if (error.is_string())
            message = error;
        else if (error.is_object() && error.contains("message") && error["message"].is_string())
            message = error["message"];
    }
    if (message.empty() && body.is_object() && body.contains("message") && body["message"].is_string())
        message = body["message"];
    if (message.empty() && body.is_discarded() && answer.body.find('<') == std::string::npos)
        message = answer.body.substr(0, 300);
    return "HTTP " + std::to_string(answer.status) + (message.empty() ? "" : ": " + message);
}

// A small, cheap model when there is a choice.
std::string model_to_try(const std::vector<std::string>& models) {
    for (const char* word : {"nano", "mini", "haiku", "flash", "lite"})
        for (const auto& model : models)
            if (model.find(word) != std::string::npos)
                return model;
    return models.empty() ? "" : models.front();
}

// Lists the models and has one of them answer, without saving anything.
json test_provider(const AddedProvider& provider, std::string key) {
    auto failed = [](const std::string& error) {
        return json{{"ok", false}, {"error", error}};
    };
    if (provider.auth == "cli") {
        key = cloud_cli_token(provider.type, nullptr);
        if (key.empty())
            return failed(provider.type == "azure" ? "The Azure CLI gave no token. Run az login where Nubols runs, then test again."
                                                   : "The Google Cloud CLI gave no token. Run gcloud auth application-default login "
                                                     "where Nubols runs, then test again.");
    }
    std::vector<std::string> found;
    if (provider.lists_models()) {
        const auto listed = ask(provider, key, provider.base_url() + "/models", nullptr);
        if (!listed.problem.empty())
            return failed(listed.problem);
        if (listed.status == 401 || listed.status == 403)
            return failed(refusal(listed));
        if (listed.status == 200)
            found = listed_model_ids(provider.type, json::parse(listed.body, nullptr, false));
    }
    const auto model = provider.models.empty() ? model_to_try(found) : provider.models.front();
    if (model.empty())
        return failed("The server answered but lists no models. Enter a model name.");
    json request = {{"model", model}};
    const auto wire = provider.wire_protocol();
    if (wire == ProviderProtocol::OpenAIResponses) {
        request["input"] = "Reply with OK.";
        request["max_output_tokens"] = 16;
    } else {
        request["messages"] = json::array({{{"role", "user"}, {"content", "Reply with OK."}}});
        request["max_tokens"] = 16;
    }
    const auto begin = std::chrono::steady_clock::now();
    const auto answer = ask(provider, key, provider.route(model).url, &request);
    if (!answer.problem.empty())
        return failed(answer.problem);
    if (answer.status != 200 || !json::parse(answer.body, nullptr, false).is_object())
        return failed(model + " did not answer. " + refusal(answer));
    auto models = provider.models;
    for (const auto& id : found)
        if (std::find(models.begin(), models.end(), id) == models.end())
            models.push_back(id);
    return {{"ok", true},
            {"model", model},
            {"models", models},
            {"milliseconds", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count()}};
}

struct Submitted {
    AddedProvider provider;
    std::string key;        // The key to use: the new one, else the saved one.
    bool key_given = false; // A new key, or an empty one to remove it.
};

// Reads the form. A saved key is never sent to an address it was not saved for.
std::optional<Submitted> read_form(const httplib::Request& req, const std::string& id, httplib::Response& res) {
    const auto body = json::parse(req.body, nullptr, false);
    std::optional<AddedProvider> current;
    if (!id.empty()) {
        current = find_added_provider(id);
        if (!current) {
            reply(res, {{"error", "This provider no longer exists."}}, 404);
            return std::nullopt;
        }
    }
    std::string error;
    const auto provider = read_added_provider(body, current, error);
    if (!provider) {
        reply(res, {{"error", error}}, 400);
        return std::nullopt;
    }
    Submitted form{*provider, "", false};
    if (body.contains("api_key") && body["api_key"].is_string()) {
        form.key = body["api_key"];
        form.key_given = true;
        while (!form.key.empty() && (form.key.back() == ' ' || form.key.back() == '\n' || form.key.back() == '\r'))
            form.key.pop_back();
        while (!form.key.empty() && form.key.front() == ' ')
            form.key.erase(0, 1);
        if (form.key.size() > 16384 || std::any_of(form.key.begin(), form.key.end(), [](unsigned char c) {
                return c <= 32 || c >= 127;
            }))
            error = "The key has spaces or characters a key cannot have. Paste it again.";
    } else if (current && provider->auth != "cli") {
        form.key = stored_api_key(added_provider_key_id(id));
        if (!form.key.empty() && current->base_url() != provider->base_url())
            error = "The address changed. Enter the key again to use it there.";
    }
    if (error.empty() && form.key.empty() && provider->type != "custom" && provider->auth != "cli")
        error = "Enter the key.";
    if (!error.empty()) {
        reply(res, {{"error", error}}, 400);
        return std::nullopt;
    }
    return form;
}

void save(const httplib::Request& req, httplib::Response& res, const std::string& id) {
    const auto form = read_form(req, id, res);
    if (!form)
        return;
    const auto saved = save_added_provider(form->provider);
    if (saved.empty())
        return reply(res, {{"error", "Could not save the provider."}}, 500);
    const auto key_id = added_provider_key_id(saved);
    if (form->provider.auth == "cli" || (form->key_given && form->key.empty())) {
        clear_api_key(key_id);
    } else if (form->key_given && !save_api_key(key_id, form->key)) {
        if (id.empty())
            remove_added_provider(saved);
        return reply(res, {{"error", "Could not save the key."}}, 500);
    }
    reply(res, provider_json(*find_added_provider(saved)), id.empty() ? 201 : 200);
}

} // namespace

void nebula::http::setup_provider_routes(httplib::Server& svr) {
    svr.Get("/providers", [](const httplib::Request&, httplib::Response& res) {
        json list = json::array();
        for (const auto& provider : added_providers())
            list.push_back(provider_json(provider));
        reply(res, {{"providers", std::move(list)}, {"types", added_provider_types()}});
    });
    svr.Post("/providers", [](const httplib::Request& req, httplib::Response& res) {
        save(req, res, "");
    });
    // With "id", tests changes to a saved provider with its saved key.
    svr.Post("/providers/test", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        const auto id = body.is_object() && body.contains("id") && body["id"].is_string() ? body["id"].get<std::string>() : "";
        if (const auto form = read_form(req, id, res))
            reply(res, test_provider(form->provider, form->key));
    });
    svr.Put(R"(/providers/([a-z0-9-]+))", [](const httplib::Request& req, httplib::Response& res) {
        save(req, res, req.matches[1]);
    });
    svr.Delete(R"(/providers/([a-z0-9-]+))", [](const httplib::Request& req, httplib::Response& res) {
        if (!remove_added_provider(req.matches[1]))
            return reply(res, {{"error", "This provider no longer exists."}}, 404);
        set_cors(res);
        res.status = 204;
    });
}
