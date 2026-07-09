#include "ir_builder.hpp"
#include <algorithm>
#include <cassert>
#include <stdexcept>

namespace toyc {
namespace ir {
namespace {

class Builder {
public:
    Builder(const CompUnit& program, const ProgramInfo& info)
        : program_(program), info_(info) {}

    IRModule build() {
        module_.globalVars = info_.globalVars;
        module_.globalConsts = info_.globalConsts;
        module_.globalVarOrder = info_.globalVarOrder;
        for (const FuncDef* func : info_.functionOrder)
            buildFunction(*func);
        return std::move(module_);
    }

private:
    const CompUnit& program_;
    const ProgramInfo& info_;
    IRModule module_;
    IRFunction* cur_ = nullptr;
    int curBlock_ = -1;

    struct LoopCtx { int headerBlock; int exitBlock; };
    std::vector<LoopCtx> loops_;

    // Local variable slot IDs (unique per function)
    std::vector<std::unordered_map<std::string, int>> scopes_;
    int nextSlot_ = 0;

    void pushScope() { scopes_.push_back({}); }
    void popScope() { scopes_.pop_back(); }

    int findSlot(const std::string& name) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) return f->second;
        }
        return -1;
    }

    int addSlot(const std::string& name) {
        int s = nextSlot_++;
        scopes_.back()[name] = s;
        return s;
    }

    BasicBlock& block(int id) { return cur_->blocks[id]; }
    BasicBlock& currentBlock() { return cur_->blocks[curBlock_]; }

    void emit(Instruction inst) { currentBlock().insts.push_back(std::move(inst)); }

    VReg emitLoadImm(std::int64_t val) {
        VReg d = cur_->newVReg();
        Instruction i{}; i.op = Op::LoadImm; i.dest = d; i.imm = val;
        emit(std::move(i)); return d;
    }

    VReg emitBinOp(Op op, VReg l, VReg r) {
        VReg d = cur_->newVReg();
        Instruction i{}; i.op = op; i.dest = d; i.src1 = l; i.src2 = r;
        emit(std::move(i)); return d;
    }

    VReg emitLoadLocal(int slot) {
        VReg d = cur_->newVReg();
        Instruction i{}; i.op = Op::LoadLocal; i.dest = d; i.imm = slot;
        emit(std::move(i)); return d;
    }

    void emitStoreLocal(int slot, VReg val) {
        Instruction i{}; i.op = Op::StoreLocal; i.src1 = val; i.imm = slot;
        emit(std::move(i));
    }

    void emitJump(int target) {
        Instruction i{}; i.op = Op::Jump; i.targetBlock = target;
        emit(std::move(i));
        addEdge(curBlock_, target);
    }

    void emitBranch(VReg cond, int trueB, int falseB) {
        Instruction i{}; i.op = Op::Branch; i.src1 = cond;
        i.targetBlock = trueB; i.falseBlock = falseB;
        emit(std::move(i));
        addEdge(curBlock_, trueB);
        addEdge(curBlock_, falseB);
    }

    void emitRet(VReg val) {
        Instruction i{}; i.op = Op::Ret; i.src1 = val;
        emit(std::move(i));
    }

    void addEdge(int from, int to) {
        auto& s = block(from).succs;
        if (std::find(s.begin(), s.end(), to) == s.end()) s.push_back(to);
        auto& p = block(to).preds;
        if (std::find(p.begin(), p.end(), from) == p.end()) p.push_back(from);
    }

    bool blockTerminated() {
        auto& insts = currentBlock().insts;
        if (insts.empty()) return false;
        auto op = insts.back().op;
        return op == Op::Jump || op == Op::Branch || op == Op::Ret;
    }

    void switchBlock(int id) { curBlock_ = id; }

    void buildFunction(const FuncDef& func) {
        module_.functions.push_back({});
        cur_ = &module_.functions.back();
        cur_->name = func.name;
        cur_->returnType = (func.returnType == ValueType::Void) ? 1 : 0;
        cur_->paramNames = func.params;
        nextSlot_ = 0;
        scopes_.clear();
        loops_.clear();

        int entry = cur_->addBlock();
        switchBlock(entry);
        pushScope();

        for (auto& pname : func.params) {
            VReg pv = cur_->newVReg();
            cur_->paramVRegs.push_back(pv);
            int slot = addSlot(pname);
            emitStoreLocal(slot, pv);
        }

        buildBlock(*func.body, false);
        if (!blockTerminated()) emitRet(emitLoadImm(0));
        popScope();
        cur_->nextBlockId = (int)cur_->blocks.size();
    }

    void buildBlock(const BlockStmt& blk, bool newScope) {
        if (newScope) pushScope();
        for (auto& s : blk.statements) {
            if (blockTerminated()) break;
            buildStmt(*s);
        }
        if (newScope) popScope();
    }

    void buildStmt(const Stmt& stmt) {
        if (auto* b = dynamic_cast<const BlockStmt*>(&stmt)) {
            buildBlock(*b, true); return;
        }
        if (dynamic_cast<const EmptyStmt*>(&stmt)) return;
        if (auto* e = dynamic_cast<const ExprStmt*>(&stmt)) {
            buildExpr(*e->expr); return;
        }
        if (auto* a = dynamic_cast<const AssignStmt*>(&stmt)) {
            buildAssign(*a); return;
        }
        if (auto* d = dynamic_cast<const DeclStmt*>(&stmt)) {
            buildDecl(*d->decl); return;
        }
        if (auto* i = dynamic_cast<const IfStmt*>(&stmt)) {
            buildIf(*i); return;
        }
        if (auto* w = dynamic_cast<const WhileStmt*>(&stmt)) {
            buildWhile(*w); return;
        }
        if (dynamic_cast<const BreakStmt*>(&stmt)) {
            emitJump(loops_.back().exitBlock); return;
        }
        if (dynamic_cast<const ContinueStmt*>(&stmt)) {
            emitJump(loops_.back().headerBlock); return;
        }
        if (auto* r = dynamic_cast<const ReturnStmt*>(&stmt)) {
            VReg v = r->expr ? buildExpr(*r->expr) : emitLoadImm(0);
            emitRet(v); return;
        }
    }

    void buildAssign(const AssignStmt& a) {
        VReg val = buildExpr(*a.value);
        int slot = findSlot(a.name);
        if (slot >= 0) {
            emitStoreLocal(slot, val);
        } else {
            Instruction i{}; i.op = Op::StoreGlobal; i.src1 = val; i.name = a.name;
            emit(std::move(i));
        }
    }

    void buildDecl(const Decl& decl) {
        VReg val;
        if (decl.isConst) {
            val = emitLoadImm(evalConstExpr(*decl.init));
        } else {
            val = buildExpr(*decl.init);
        }
        int slot = addSlot(decl.name);
        emitStoreLocal(slot, val);
    }

    void buildIf(const IfStmt& ifStmt) {
        VReg cond = buildExpr(*ifStmt.condition);
        int thenB = cur_->addBlock();
        int elseB = cur_->addBlock();
        int joinB = cur_->addBlock();
        emitBranch(cond, thenB, elseB);

        switchBlock(thenB);
        buildStmt(*ifStmt.thenBranch);
        if (!blockTerminated()) emitJump(joinB);

        switchBlock(elseB);
        if (ifStmt.elseBranch) buildStmt(*ifStmt.elseBranch);
        if (!blockTerminated()) emitJump(joinB);

        switchBlock(joinB);
    }

    void buildWhile(const WhileStmt& w) {
        int headerB = cur_->addBlock();
        int bodyB = cur_->addBlock();
        int exitB = cur_->addBlock();

        emitJump(headerB);
        switchBlock(headerB);
        VReg cond = buildExpr(*w.condition);
        emitBranch(cond, bodyB, exitB);

        loops_.push_back({headerB, exitB});
        switchBlock(bodyB);
        buildStmt(*w.body);
        if (!blockTerminated()) emitJump(headerB);
        loops_.pop_back();

        switchBlock(exitB);
    }

    VReg buildExpr(const Expr& expr) {
        if (auto* lit = dynamic_cast<const IntLiteral*>(&expr))
            return emitLoadImm(lit->value);
        if (auto* id = dynamic_cast<const IdentifierExpr*>(&expr))
            return buildIdentifier(*id);
        if (auto* un = dynamic_cast<const UnaryExpr*>(&expr))
            return buildUnary(*un);
        if (auto* bin = dynamic_cast<const BinaryExpr*>(&expr))
            return buildBinary(*bin);
        if (auto* call = dynamic_cast<const CallExpr*>(&expr))
            return buildCall(*call);
        return emitLoadImm(0);
    }

    VReg buildIdentifier(const IdentifierExpr& id) {
        int slot = findSlot(id.name);
        if (slot >= 0) return emitLoadLocal(slot);
        auto ci = info_.globalConsts.find(id.name);
        if (ci != info_.globalConsts.end()) return emitLoadImm(ci->second);
        VReg d = cur_->newVReg();
        Instruction i{}; i.op = Op::LoadGlobal; i.dest = d; i.name = id.name;
        emit(std::move(i));
        return d;
    }

    VReg buildUnary(const UnaryExpr& un) {
        VReg operand = buildExpr(*un.operand);
        switch (un.op) {
            case UnaryOp::Plus: return operand;
            case UnaryOp::Minus: {
                VReg d = cur_->newVReg();
                Instruction i{}; i.op = Op::Neg; i.dest = d; i.src1 = operand;
                emit(std::move(i)); return d;
            }
            case UnaryOp::LogicalNot: {
                VReg d = cur_->newVReg();
                Instruction i{}; i.op = Op::LogicalNot; i.dest = d; i.src1 = operand;
                emit(std::move(i)); return d;
            }
        }
        return operand;
    }

    VReg buildBinary(const BinaryExpr& bin) {
        if (bin.op == BinaryOp::LogicalAnd) return buildLogicalAnd(bin);
        if (bin.op == BinaryOp::LogicalOr) return buildLogicalOr(bin);
        VReg l = buildExpr(*bin.lhs);
        VReg r = buildExpr(*bin.rhs);
        Op irop{};
        switch (bin.op) {
            case BinaryOp::Add: irop = Op::Add; break;
            case BinaryOp::Sub: irop = Op::Sub; break;
            case BinaryOp::Mul: irop = Op::Mul; break;
            case BinaryOp::Div: irop = Op::Div; break;
            case BinaryOp::Mod: irop = Op::Mod; break;
            case BinaryOp::Less: irop = Op::Lt; break;
            case BinaryOp::Greater: irop = Op::Gt; break;
            case BinaryOp::LessEqual: irop = Op::Le; break;
            case BinaryOp::GreaterEqual: irop = Op::Ge; break;
            case BinaryOp::Equal: irop = Op::Eq; break;
            case BinaryOp::NotEqual: irop = Op::Ne; break;
            default: irop = Op::Add; break;
        }
        return emitBinOp(irop, l, r);
    }

    VReg buildLogicalAnd(const BinaryExpr& bin) {
        int rhsB = cur_->addBlock();
        int falseB = cur_->addBlock();
        int joinB = cur_->addBlock();
        int resultSlot = nextSlot_++;

        VReg l = buildExpr(*bin.lhs);
        emitBranch(l, rhsB, falseB);

        switchBlock(rhsB);
        VReg r = buildExpr(*bin.rhs);
        VReg rz = emitBinOp(Op::Ne, r, emitLoadImm(0));
        emitStoreLocal(resultSlot, rz);
        emitJump(joinB);

        switchBlock(falseB);
        emitStoreLocal(resultSlot, emitLoadImm(0));
        emitJump(joinB);

        switchBlock(joinB);
        return emitLoadLocal(resultSlot);
    }

    VReg buildLogicalOr(const BinaryExpr& bin) {
        int rhsB = cur_->addBlock();
        int trueB = cur_->addBlock();
        int joinB = cur_->addBlock();
        int resultSlot = nextSlot_++;

        VReg l = buildExpr(*bin.lhs);
        emitBranch(l, trueB, rhsB);

        switchBlock(rhsB);
        VReg r = buildExpr(*bin.rhs);
        VReg rz = emitBinOp(Op::Ne, r, emitLoadImm(0));
        emitStoreLocal(resultSlot, rz);
        emitJump(joinB);

        switchBlock(trueB);
        emitStoreLocal(resultSlot, emitLoadImm(1));
        emitJump(joinB);

        switchBlock(joinB);
        return emitLoadLocal(resultSlot);
    }

    VReg buildCall(const CallExpr& call) {
        std::vector<VReg> args;
        for (auto& a : call.arguments) args.push_back(buildExpr(*a));
        VReg d = cur_->newVReg();
        Instruction i{}; i.op = Op::Call; i.dest = d;
        i.name = call.callee; i.callArgs = std::move(args);
        emit(std::move(i));
        return d;
    }

    std::int32_t evalConstExpr(const Expr& expr) {
        if (auto* lit = dynamic_cast<const IntLiteral*>(&expr))
            return lit->value;
        if (auto* id = dynamic_cast<const IdentifierExpr*>(&expr)) {
            auto ci = info_.globalConsts.find(id->name);
            if (ci != info_.globalConsts.end()) return ci->second;
            return 0;
        }
        if (auto* un = dynamic_cast<const UnaryExpr*>(&expr)) {
            auto v = evalConstExpr(*un->operand);
            if (un->op == UnaryOp::Minus) return -v;
            if (un->op == UnaryOp::LogicalNot) return v == 0 ? 1 : 0;
            return v;
        }
        if (auto* bin = dynamic_cast<const BinaryExpr*>(&expr)) {
            auto l = evalConstExpr(*bin->lhs);
            auto r = evalConstExpr(*bin->rhs);
            switch (bin->op) {
                case BinaryOp::Add: return l + r;
                case BinaryOp::Sub: return l - r;
                case BinaryOp::Mul: return l * r;
                case BinaryOp::Div: return r ? l / r : 0;
                case BinaryOp::Mod: return r ? l % r : 0;
                default: return 0;
            }
        }
        return 0;
    }
};

}  // namespace

IRModule buildIR(const CompUnit& program, const ProgramInfo& info) {
    Builder builder(program, info);
    return builder.build();
}

}  // namespace ir
}  // namespace toyc
