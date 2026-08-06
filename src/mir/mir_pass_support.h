#pragma once

#include "mir_pass_internal.h"
#include "mir_range_analysis.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#define MC_DEFINE_MIR_PASS_FACTORY(Pass) \
    std::unique_ptr<MirPass> create##Pass() { return std::make_unique<Pass>(); }
