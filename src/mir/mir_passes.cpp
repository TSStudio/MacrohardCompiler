#include "mir_pass_internal.h"
#include "mir_range_analysis.h"

#include <iostream>
#include <sstream>
#include <utility>

namespace mc {

using namespace mir_detail;

std::vector<std::string> availableMirPasses() { return passRegistry(); }

std::vector<std::string> defaultMirPassPipeline(int optLevel) {
    std::set<std::string> selected = presetPasses(optLevel);
    std::vector<std::string> result;
    for (const std::string& pass : optimizedPassSchedule()) {
        if (selected.find(pass) != selected.end()) result.push_back(pass);
    }
    return result;
}

bool mirPassEnabledAtLevel(const std::string& name, int optLevel) {
    std::set<std::string> enabled = presetPasses(optLevel);
    return enabled.find(name) != enabled.end();
}

MirPassPipeline::MirPassPipeline(MirPassConfig config) : config_(std::move(config)) {
    for (const std::string& pass : config_.enable) {
        (void)makePass(pass);
    }
    for (const std::string& pass : config_.disable) {
        (void)makePass(pass);
    }
    for (const std::string& pass : config_.pipeline) {
        (void)makePass(pass);
    }

    std::set<std::string> disabled(config_.disable.begin(), config_.disable.end());
    if (disabled.find("modular-multiply-idiom") != disabled.end()) {
        disabled.insert("arithmetic-recurrence");
    }
    if (disabled.find("recursive-modular-range") != disabled.end()) {
        disabled.insert("array-region-range-prop");
        disabled.insert("divide-conquer-modular-domain");
        disabled.insert("bounded-remainder-reduce");
    }
    if (disabled.find("nonnegative-range-prop") != disabled.end()) {
        disabled.insert("integer-range-prop");
    }
    if (disabled.find("integer-range-prop") != disabled.end()) {
        disabled.insert("nonnegative-range-prop");
    }
    std::vector<std::string> schedule;
    if (!config_.pipeline.empty()) {
        schedule = config_.pipeline;
    } else {
        std::set<std::string> selected = presetPasses(config_.optLevel);
        selected.insert(config_.enable.begin(), config_.enable.end());
        std::vector<std::string> templateSchedule =
            config_.optLevel > 0 ? optimizedPassSchedule() : passRegistry();
        for (const std::string& pass : templateSchedule) {
            if (selected.find(pass) != selected.end()) schedule.push_back(pass);
        }
        std::set<std::string> scheduled(schedule.begin(), schedule.end());
        for (const std::string& pass : config_.enable) {
            if (scheduled.insert(pass).second) schedule.push_back(pass);
        }
    }

    for (const std::string& pass : schedule) {
        if (disabled.find(pass) == disabled.end()) passes_.push_back(makePass(pass));
    }
}

void MirPassPipeline::run(MirModule& module) {
    for (std::size_t invocation = 0; invocation < passes_.size(); ++invocation) {
        auto& pass = passes_[invocation];
        const bool changed = pass->run(module);
        if (config_.trace) {
            std::cerr << "[mir-pass " << invocation + 1 << '/' << passes_.size()
                      << "] " << pass->name() << ": "
                      << (changed ? "changed" : "no-change") << '\n';
        }
        if (changed) {
            module.metadata["optimized"] = "true";
            if (pass->name() != "integer-range-prop" &&
                pass->name() != "nonnegative-range-prop") {
                clearMirIntegerRanges(module);
            }
        }
    }
    if (!passes_.empty()) {
        std::ostringstream names;
        for (std::size_t i = 0; i < passes_.size(); ++i) {
            if (i != 0) {
                names << ',';
            }
            names << passes_[i]->name();
        }
        module.metadata["passes"] = names.str();
    }
}

}  // namespace mc
