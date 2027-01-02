// statewalk driver for the race models (driver protocol 1: JSON lines on stdin and stdout), with lci in its own
// process. Their states are moments between two steps of one thread, which nothing outside the process can hold or
// see; models/driver/lci_driver.py drives every model that the public surface can show.
//
// This file is the protocol. The bindings of each model are a file of their own (model.h).

#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "model.h"

namespace {

using lci::model_driver::Model;
using nlohmann::json;

const std::map<std::string, std::function<std::unique_ptr<Model>()>> kModels = {
    {"failed-build-race", lci::model_driver::make_failed_build},
    {"flush-during-rewatch-race",
     lci::model_driver::make_flush_during_rewatch},
    {"half-written-index-race", lci::model_driver::make_half_written_index},
};

json answer(const json& request, std::unique_ptr<Model>& model) {
    const auto op = request.at("op").get<std::string>();
    if (op == "hello") {
        const auto name = request.at("model").get<std::string>();
        const auto it = kModels.find(name);
        if (it == kModels.end()) {
            return {{"result", "fault"},
                    {"message", "no bindings for model " + name}};
        }
        model = it->second();
        return {{"result", "ok"},
                {"driver", "lci-model-driver"},
                {"adapters", {"in-process"}},
                {"capabilities", json::array()}};
    }
    if (op == "bye") {
        model.reset();
        return {{"result", "ok"}};
    }
    if (model == nullptr) {
        return {{"result", "fault"}, {"message", op + " before hello"}};
    }
    if (op == "reset") {
        model->reset(request.at("fixture").get<std::string>());
        return {{"result", "ok"}};
    }
    if (op == "perform" || op == "advance") {
        model->perform(request.at("action").get<std::string>(),
                       request.at("instance").get<std::string>());
        return {{"result", "done"}};
    }
    if (op == "observe") {
        return {{"result", "ok"},
                {"state",
                 model->observe(request.at("instance").get<std::string>())}};
    }
    return {{"result", "fault"}, {"message", "unknown op " + op}};
}

}  // namespace

int main() {
    std::unique_ptr<Model> model;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        json request;
        json reply;
        bool over = false;
        try {
            request = json::parse(line);
            over = request.at("op") == "bye";
            reply = answer(request, model);
        } catch (const lci::model_driver::Unsupported& e) {
            reply = {{"result", "unsupported"}, {"message", e.what()}};
        } catch (const std::exception& e) {
            reply = {{"result", "fault"}, {"message", e.what()}};
        }
        reply["id"] = request.is_object() ? request.value("id", json()) : json();
        std::cout << reply.dump() << std::endl;
        if (over) break;
    }
    return 0;
}
