#pragma once

#include "ir.hpp"
#include <iosfwd>

namespace toyc {
namespace ir {

void emitRiscV(const IRModule& module, std::ostream& output);

}  // namespace ir
}  // namespace toyc
