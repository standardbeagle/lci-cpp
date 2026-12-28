// Integration routes for third-party clients: POST /summary and
// POST /modules. The HTTP layer only decodes, gates and serializes; the
// shapes are built by insight_api (include/lci/server/insight_api.h) from
// the code_insight data model, and documented in docs/INTEGRATION.md.

#include <lci/server/server.h>

#include <string>

#include <lci/indexing/master_index.h>
#include <lci/server/insight_api.h>

namespace lci {

namespace {

/// An empty body means "all defaults" for these routes (a bare
/// `curl -X POST /summary` is the natural first call); anything else must
/// parse. Returns false on malformed JSON.
bool parse_body(const std::string& raw, nlohmann::json& body) {
    if (raw.find_first_not_of(" \t\r\n") == std::string::npos) {
        body = nlohmann::json::object();
        return true;
    }
    try {
        body = nlohmann::json::parse(raw);
    } catch (const nlohmann::json::exception&) {
        return false;
    }
    return true;
}

}  // namespace

void IndexServer::handle_summary(const httplib::Request& req,
                                 httplib::Response& res) {
    if (!require_ready(res)) return;
    nlohmann::json body;
    if (!parse_body(req.body, body)) {
        error_response(res, 400, "invalid JSON body");
        return;
    }
    insight_api::SummaryRequest request;
    std::string error;
    if (!insight_api::decode_summary_request(body, request, error)) {
        error_response(res, 400, error);
        return;
    }
    auto reply = insight_api::build_summary(*indexer_, request);
    if (reply.status != 200) {
        error_response(res, reply.status,
                       reply.body.value("error", std::string("bad request")));
        return;
    }
    json_response(res, reply.body);
}

void IndexServer::handle_modules(const httplib::Request& req,
                                 httplib::Response& res) {
    if (!require_ready(res)) return;
    nlohmann::json body;
    if (!parse_body(req.body, body)) {
        error_response(res, 400, "invalid JSON body");
        return;
    }
    insight_api::ModulesRequest request;
    std::string error;
    if (!insight_api::decode_modules_request(body, request, error)) {
        error_response(res, 400, error);
        return;
    }
    auto reply = insight_api::build_modules(*indexer_, request);
    if (reply.status != 200) {
        error_response(res, reply.status,
                       reply.body.value("error", std::string("bad request")));
        return;
    }
    json_response(res, reply.body);
}

}  // namespace lci
