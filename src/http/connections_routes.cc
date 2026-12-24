#include "http/connections_routes.hpp"
#include "client/connections.hpp"
#include "http/response.hpp"
#include "util/json.hpp"

#include <stdexcept>

namespace nebula::http {
namespace {
using json = nebula::Json;
using namespace nebula::client;

void reply(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void fail(httplib::Response& res, int status, const std::string& error) {
    reply(res, status, {{"error", error}});
}

bool printable(const std::string& value, std::size_t limit) {
    if (value.size() > limit)
        return false;
    for (const unsigned char c : value)
        if (c < 32 || c == 127)
            return false;
    return true;
}

json listed(const Connection& entry) {
    return {{"name", entry.name}, {"address", entry.address}, {"workspace", entry.workspace}};
}
} // namespace

void setup_connections_routes(httplib::Server& svr) {
    // The Cloud session, with its device token, for the frontend that connects.
    svr.Get("/connections/cloud", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        const auto cloud = load_cloud_session();
        if (!cloud)
            return reply(res, 200, {{"cloud", nullptr}});
        reply(res, 200,
              {{"cloud",
                {{"origin", cloud->origin},
                 {"workspace_id", cloud->workspace_id},
                 {"token", cloud->token},
                 {"url", cloud->url},
                 {"auto_connect", cloud->auto_connect}}}});
    });

    svr.Put("/connections/cloud", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object())
            return fail(res, 400, "Send a JSON object.");
        CloudSession session;
        session.origin = body.value("origin", "");
        session.workspace_id = body.value("workspace_id", "");
        session.token = body.value("token", "");
        session.url = body.value("url", "");
        session.auto_connect = body.value("auto_connect", true);
        if (session.origin.rfind("https://", 0) != 0 && session.origin.rfind("http://127.0.0.1", 0) != 0 &&
            session.origin.rfind("http://localhost", 0) != 0)
            return fail(res, 400, "origin must be an HTTPS address.");
        if (session.workspace_id.empty() || session.token.empty() || session.url.empty() || !printable(session.origin, 512) ||
            !printable(session.workspace_id, 256) || !printable(session.token, 1024) || !printable(session.url, 1024))
            return fail(res, 400, "origin, workspace_id, token and url are required.");
        save_cloud_session(session);
        reply(res, 200, {{"ok", true}});
    });

    svr.Delete("/connections/cloud", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        clear_cloud_session();
        res.status = 204;
    });

    svr.Get("/connections", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        json list = json::array();
        try {
            for (const auto& entry : connections())
                list.push_back(listed(entry));
        } catch (const std::exception& error) {
            return fail(res, 500, error.what());
        }
        reply(res, 200, {{"connections", list}, {"cloud", load_cloud_session().has_value()}});
    });

    svr.Post("/connections", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("name") || !body["name"].is_string() || !body.contains("address") ||
            !body["address"].is_string())
            return fail(res, 400, "name and address are required.");
        Connection entry{body["name"], body["address"], body.value("workspace", "")};
        if (!connection_name(entry.name) || entry.name == "cloud" || entry.name == "local")
            return fail(res, 400, "Use letters, digits, dot, dash or underscore for the name.");
        if (entry.address.empty() || !printable(entry.address, 512) || !printable(entry.workspace, 4096))
            return fail(res, 400, "Invalid address or folder.");
        if (const auto existing = find_connection(entry.name)) {
            // Saving the same connection again is not an error.
            if (existing->address == entry.address && existing->workspace == entry.workspace)
                return reply(res, 200, listed(entry));
            return fail(res, 409, "A connection with that name already exists.");
        }
        try {
            save_connection(entry);
        } catch (const std::exception& error) {
            return fail(res, 409, error.what());
        }
        reply(res, 201, listed(entry));
    });

    svr.Delete(R"(/connections/([A-Za-z0-9._-]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string name = req.matches[1];
        if (!find_connection(name))
            return fail(res, 404, "No such connection.");
        try {
            remove_connection(name);
        } catch (const std::exception& error) {
            return fail(res, 500, error.what());
        }
        res.status = 204;
    });
}
} // namespace nebula::http
