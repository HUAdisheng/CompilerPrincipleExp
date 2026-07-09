#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>

namespace toyc {
namespace ir {

using VReg = int;
constexpr VReg VREG_NONE = -1;

enum class Op {
    Add, Sub, Mul, Div, Mod,
    Neg,
    Lt, Gt, Le, Ge, Eq, Ne,
    LogicalNot,
    LoadImm,
    Copy,
    LoadLocal,
    StoreLocal,
    LoadGlobal,
    StoreGlobal,
    Call,
    Jump,
    Branch,
    Ret,
    Phi,
    Shl, Shr,
};

struct Instruction {
    Op op;
    VReg dest = VREG_NONE;
    VReg src1 = VREG_NONE;
    VReg src2 = VREG_NONE;
    std::int64_t imm = 0;
    std::string name;
    std::vector<VReg> callArgs;
    int targetBlock = -1;
    int falseBlock = -1;
    std::vector<std::pair<int, VReg>> phiSources;
};

struct BasicBlock {
    int id = -1;
    std::vector<Instruction> insts;
    std::vector<int> preds;
    std::vector<int> succs;
};

struct IRFunction {
    std::string name;
    int returnType = 0; // 0=int, 1=void
    std::vector<std::string> paramNames;
    std::vector<VReg> paramVRegs;
    std::vector<BasicBlock> blocks;
    int nextVReg = 0;
    int nextBlockId = 0;

    VReg newVReg() { return nextVReg++; }
    int addBlock();
};

struct IRModule {
    std::vector<IRFunction> functions;
    std::unordered_map<std::string, std::int32_t> globalVars;
    std::unordered_map<std::string, std::int32_t> globalConsts;
    std::vector<std::string> globalVarOrder;
};

}  // namespace ir
}  // namespace toyc
