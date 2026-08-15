#pragma once

#include <memory>
#include <string>
#include <vector>

#include "ir.h"

namespace mc {

struct MirPassConfig {
    int optLevel = 0;
    bool trace = false;
    std::vector<std::string> enable;
    std::vector<std::string> disable;
    std::vector<std::string> pipeline;
};

std::vector<std::string> availableMirPasses();
std::vector<std::string> defaultMirPassPipeline(int optLevel);
bool mirPassEnabledAtLevel(const std::string& name, int optLevel);

class MirPass {
public:
    virtual ~MirPass() = default;
    virtual std::string name() const = 0;
    virtual bool run(MirModule& module) = 0;
};

class MirPassPipeline {
public:
    explicit MirPassPipeline(MirPassConfig config);

    void run(MirModule& module);

private:
    MirPassConfig config_;
    std::vector<std::unique_ptr<MirPass>> passes_;
};

}  // namespace mc
