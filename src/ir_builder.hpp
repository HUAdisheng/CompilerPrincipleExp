#pragma once

#include "ir.hpp"
#include "ast.hpp"
#include "semantic.hpp"

namespace toyc {
namespace ir {

IRModule buildIR(const CompUnit& program, const ProgramInfo& info);

}  // namespace ir
}  // namespace toyc
