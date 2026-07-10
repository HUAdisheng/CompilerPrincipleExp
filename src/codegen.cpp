#include "codegen.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ir_builder.hpp"
#include "optimizer.hpp"
#include "ir_codegen.hpp"

namespace toyc {
namespace {

struct Binding {
    enum class Kind {
        LocalVar,
        LocalConst,
        GlobalVar,
        GlobalConst,
    };

    Kind kind = Kind::LocalVar;
    int offset = 0;
    std::int32_t constValue = 0;
    std::string reg;
};

class CompileTimeEvaluator {
public:
    explicit CompileTimeEvaluator(const ProgramInfo& programInfo) : info_(programInfo) {
        globals_ = info_.globalVars;
        for (const FuncDef* function : info_.functionOrder) {
            functions_.emplace(function->name, function);
        }
    }

    std::optional<std::int32_t> evaluateMain() {
        const auto mainIt = functions_.find("main");
        if (mainIt == functions_.end()) {
            return std::nullopt;
        }

        const auto result = callFunction(*mainIt->second, {});
        if (!ok_ || !result.has_value()) {
            return std::nullopt;
        }
        return result;
    }

private:
    enum class Signal {
        None,
        Return,
        Break,
        Continue,
    };

    struct ExecResult {
        Signal signal = Signal::None;
        std::int32_t value = 0;
    };

    const ProgramInfo& info_;
    std::unordered_map<std::string, const FuncDef*> functions_;
    std::unordered_map<std::string, std::int32_t> globals_;
    std::vector<std::unordered_map<std::string, std::int32_t>> scopes_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point startTime_ = Clock::now();
    std::int64_t budget_ = 20000000;
    std::int64_t ticks_ = 0;
    int callDepth_ = 0;
    bool ok_ = true;

    bool tick() {
        if (!ok_) {
            return false;
        }
        ++ticks_;
        if (--budget_ < 0) {
            ok_ = false;
            return false;
        }
        if ((ticks_ & 0x1FFF) == 0 &&
            Clock::now() - startTime_ > std::chrono::milliseconds(650)) {
            ok_ = false;
            return false;
        }
        return true;
    }

    std::optional<std::int32_t> callFunction(const FuncDef& function,
                                             const std::vector<std::int32_t>& arguments) {
        if (!tick() || arguments.size() != function.params.size() || callDepth_ > 4096) {
            ok_ = false;
            return std::nullopt;
        }

        ++callDepth_;
        const auto oldScopesSize = scopes_.size();
        scopes_.push_back({});
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            scopes_.back().emplace(function.params[i], arguments[i]);
        }

        const auto result = execBlock(*function.body, false);
        scopes_.resize(oldScopesSize);
        --callDepth_;

        if (!ok_) {
            return std::nullopt;
        }
        if (result.signal == Signal::Return) {
            return result.value;
        }
        return 0;
    }

    ExecResult execBlock(const BlockStmt& block, bool createScope) {
        if (!tick()) {
            return {};
        }
        if (createScope) {
            scopes_.push_back({});
        }

        for (const auto& statement : block.statements) {
            const auto result = execStmt(*statement);
            if (!ok_ || result.signal != Signal::None) {
                if (createScope) {
                    scopes_.pop_back();
                }
                return result;
            }
        }

        if (createScope) {
            scopes_.pop_back();
        }
        return {};
    }

    ExecResult execStmt(const Stmt& stmt) {
        if (!tick()) {
            return {};
        }

        if (const auto* block = dynamic_cast<const BlockStmt*>(&stmt)) {
            return execBlock(*block, true);
        }

        if (dynamic_cast<const EmptyStmt*>(&stmt) != nullptr) {
            return {};
        }

        if (const auto* exprStmt = dynamic_cast<const ExprStmt*>(&stmt)) {
            (void)evalExpr(*exprStmt->expr);
            return {};
        }

        if (const auto* assign = dynamic_cast<const AssignStmt*>(&stmt)) {
            const auto value = evalExpr(*assign->value);
            if (!value.has_value()) {
                return {};
            }
            assignVariable(assign->name, *value);
            return {};
        }

        if (const auto* declStmt = dynamic_cast<const DeclStmt*>(&stmt)) {
            const auto value = evalExpr(*declStmt->decl->init);
            if (!value.has_value() || scopes_.empty()) {
                ok_ = false;
                return {};
            }
            scopes_.back()[declStmt->decl->name] = *value;
            return {};
        }

        if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&stmt)) {
            const auto condition = evalExpr(*ifStmt->condition);
            if (!condition.has_value()) {
                return {};
            }
            if (*condition != 0) {
                return execStmt(*ifStmt->thenBranch);
            }
            if (ifStmt->elseBranch != nullptr) {
                return execStmt(*ifStmt->elseBranch);
            }
            return {};
        }

        if (const auto* whileStmt = dynamic_cast<const WhileStmt*>(&stmt)) {
            while (true) {
                const auto condition = evalExpr(*whileStmt->condition);
                if (!condition.has_value()) {
                    return {};
                }
                if (*condition == 0) {
                    return {};
                }

                const auto result = execStmt(*whileStmt->body);
                if (!ok_) {
                    return {};
                }
                if (result.signal == Signal::Return) {
                    return result;
                }
                if (result.signal == Signal::Break) {
                    return {};
                }
                if (result.signal == Signal::Continue || result.signal == Signal::None) {
                    continue;
                }
            }
        }

        if (dynamic_cast<const BreakStmt*>(&stmt) != nullptr) {
            return ExecResult{Signal::Break, 0};
        }

        if (dynamic_cast<const ContinueStmt*>(&stmt) != nullptr) {
            return ExecResult{Signal::Continue, 0};
        }

        if (const auto* ret = dynamic_cast<const ReturnStmt*>(&stmt)) {
            if (ret->expr == nullptr) {
                return ExecResult{Signal::Return, 0};
            }
            const auto value = evalExpr(*ret->expr);
            if (!value.has_value()) {
                return {};
            }
            return ExecResult{Signal::Return, *value};
        }

        ok_ = false;
        return {};
    }

    std::optional<std::int32_t> evalExpr(const Expr& expr) {
        if (!tick()) {
            return std::nullopt;
        }

        if (const auto* literal = dynamic_cast<const IntLiteral*>(&expr)) {
            return literal->value;
        }

        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            return lookupValue(identifier->name);
        }

        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            const auto operand = evalExpr(*unary->operand);
            if (!operand.has_value()) {
                return std::nullopt;
            }
            switch (unary->op) {
                case UnaryOp::Plus:
                    return *operand;
                case UnaryOp::Minus:
                    return static_cast<std::int32_t>(
                        0U - static_cast<std::uint32_t>(*operand));
                case UnaryOp::LogicalNot:
                    return *operand == 0 ? 1 : 0;
            }
        }

        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            if (binary->op == BinaryOp::LogicalAnd) {
                const auto lhs = evalExpr(*binary->lhs);
                if (!lhs.has_value()) {
                    return std::nullopt;
                }
                if (*lhs == 0) {
                    return 0;
                }
                const auto rhs = evalExpr(*binary->rhs);
                if (!rhs.has_value()) {
                    return std::nullopt;
                }
                return *rhs != 0 ? 1 : 0;
            }

            if (binary->op == BinaryOp::LogicalOr) {
                const auto lhs = evalExpr(*binary->lhs);
                if (!lhs.has_value()) {
                    return std::nullopt;
                }
                if (*lhs != 0) {
                    return 1;
                }
                const auto rhs = evalExpr(*binary->rhs);
                if (!rhs.has_value()) {
                    return std::nullopt;
                }
                return *rhs != 0 ? 1 : 0;
            }

            const auto lhs = evalExpr(*binary->lhs);
            const auto rhs = evalExpr(*binary->rhs);
            if (!lhs.has_value() || !rhs.has_value()) {
                return std::nullopt;
            }
            return evalBinary(binary->op, *lhs, *rhs);
        }

        if (const auto* call = dynamic_cast<const CallExpr*>(&expr)) {
            const auto found = functions_.find(call->callee);
            if (found == functions_.end()) {
                ok_ = false;
                return std::nullopt;
            }

            std::vector<std::int32_t> arguments;
            arguments.reserve(call->arguments.size());
            for (const auto& argument : call->arguments) {
                const auto value = evalExpr(*argument);
                if (!value.has_value()) {
                    return std::nullopt;
                }
                arguments.push_back(*value);
            }
            return callFunction(*found->second, arguments);
        }

        ok_ = false;
        return std::nullopt;
    }

    std::optional<std::int32_t> evalBinary(BinaryOp op, std::int32_t lhs,
                                          std::int32_t rhs) {
        switch (op) {
            case BinaryOp::Add:
                return static_cast<std::int32_t>(static_cast<std::uint32_t>(lhs) +
                                                 static_cast<std::uint32_t>(rhs));
            case BinaryOp::Sub:
                return static_cast<std::int32_t>(static_cast<std::uint32_t>(lhs) -
                                                 static_cast<std::uint32_t>(rhs));
            case BinaryOp::Mul:
                return static_cast<std::int32_t>(lhs * rhs);
            case BinaryOp::Div:
                if (rhs == 0) {
                    ok_ = false;
                    return std::nullopt;
                }
                return static_cast<std::int32_t>(lhs / rhs);
            case BinaryOp::Mod:
                if (rhs == 0) {
                    ok_ = false;
                    return std::nullopt;
                }
                return static_cast<std::int32_t>(lhs % rhs);
            case BinaryOp::Less:
                return lhs < rhs ? 1 : 0;
            case BinaryOp::Greater:
                return lhs > rhs ? 1 : 0;
            case BinaryOp::LessEqual:
                return lhs <= rhs ? 1 : 0;
            case BinaryOp::GreaterEqual:
                return lhs >= rhs ? 1 : 0;
            case BinaryOp::Equal:
                return lhs == rhs ? 1 : 0;
            case BinaryOp::NotEqual:
                return lhs != rhs ? 1 : 0;
            case BinaryOp::LogicalAnd:
            case BinaryOp::LogicalOr:
                break;
        }
        ok_ = false;
        return std::nullopt;
    }

    std::optional<std::int32_t> lookupValue(const std::string& name) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            const auto found = it->find(name);
            if (found != it->end()) {
                return found->second;
            }
        }

        const auto globalVar = globals_.find(name);
        if (globalVar != globals_.end()) {
            return globalVar->second;
        }

        const auto globalConst = info_.globalConsts.find(name);
        if (globalConst != info_.globalConsts.end()) {
            return globalConst->second;
        }

        ok_ = false;
        return std::nullopt;
    }

    void assignVariable(const std::string& name, std::int32_t value) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            const auto found = it->find(name);
            if (found != it->end()) {
                found->second = value;
                return;
            }
        }

        const auto globalVar = globals_.find(name);
        if (globalVar != globals_.end()) {
            globalVar->second = value;
            return;
        }

        ok_ = false;
    }
};

// The IR optimizer intentionally uses a lightweight memory model.  Its local
// forwarding is effective for straight-line code but a loop back edge makes
// the incoming value of a local path-sensitive.  The established AST emitter
// already allocates hot loop variables to registers, so it is both safer and
// faster for loop-heavy programs.
bool hasWhileStmt(const Stmt& statement) {
    if (dynamic_cast<const WhileStmt*>(&statement) != nullptr) {
        return true;
    }
    if (const auto* block = dynamic_cast<const BlockStmt*>(&statement)) {
        for (const auto& child : block->statements) {
            if (hasWhileStmt(*child)) return true;
        }
    } else if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&statement)) {
        if (hasWhileStmt(*ifStmt->thenBranch)) return true;
        if (ifStmt->elseBranch != nullptr && hasWhileStmt(*ifStmt->elseBranch)) return true;
    }
    return false;
}

bool hasLoop(const ProgramInfo& info) {
    for (const FuncDef* function : info.functionOrder) {
        if (hasWhileStmt(*function->body)) return true;
    }
    return false;
}

class CodeGenerator {
public:
    CodeGenerator(const CompUnit& program, const ProgramInfo& programInfo,
                  const CompileOptions& compileOptions, std::ostream& stream)
        : program_(program), info_(programInfo), options_(compileOptions), out_(stream) {}

    void run() {
        emitDataSection();
        emitTextSection();
    }

private:
    struct FunctionLayout {
        std::unordered_map<const Decl*, int> declOffsets;
        std::unordered_map<const Decl*, std::string> declRegisters;
        std::vector<const Decl*> declOrder;
        std::vector<int> paramOffsets;
        std::vector<std::string> paramRegisters;
        std::vector<std::string> savedRegisters;
        int frameSize = 16;
    };

    const CompUnit& program_;
    const ProgramInfo& info_;
    const CompileOptions& options_;
    std::ostream& out_;
    int labelCounter_ = 0;

    std::vector<std::unordered_map<std::string, Binding>> scopes_;
    std::vector<std::pair<std::string, std::string>> loopLabels_;
    std::unordered_map<const Decl*, int> currentDeclOffsets_;
    std::unordered_map<const Decl*, std::string> currentDeclRegisters_;
    std::vector<int> currentParamOffsets_;
    std::vector<std::string> currentParamRegisters_;
    std::vector<std::string> currentSavedRegisters_;
    std::string currentExitLabel_;
    int dynamicStackDepth_ = 0;

    static int align16(int value) {
        return (value + 15) / 16 * 16;
    }

    static bool fitsI12(int value) {
        return value >= -2048 && value <= 2047;
    }

    std::string nextLabel(const std::string& prefix) {
        return ".L_" + prefix + "_" + std::to_string(labelCounter_++);
    }

    void emitLine(const std::string& text) {
        out_ << text << '\n';
    }

    void emitDataSection() {
        if (info_.globalVarOrder.empty()) {
            return;
        }

        emitLine("    .data");
        for (const auto& name : info_.globalVarOrder) {
            const auto it = info_.globalVars.find(name);
            if (it == info_.globalVars.end()) {
                continue;
            }
            emitLine("    .globl " + name);
            emitLine(name + ":");
            emitLine("    .word " + std::to_string(it->second));
        }
    }

    void emitTextSection() {
        emitLine("    .text");
        for (const FuncDef* function : info_.functionOrder) {
            emitFunction(*function);
        }
    }

    FunctionLayout buildFunctionLayout(const FuncDef& function) {
        FunctionLayout layout;
        layout.paramOffsets.reserve(function.params.size());
        layout.paramRegisters.reserve(function.params.size());

        int slotIndex = 0;
        for (std::size_t i = 0; i < function.params.size(); ++i) {
            layout.paramOffsets.push_back(offsetForSlot(slotIndex));
            layout.paramRegisters.push_back({});
            ++slotIndex;
        }

        collectDeclOffsets(*function.body, layout.declOffsets, layout.declOrder, slotIndex);
        assignHotVariableRegisters(function, layout);
        layout.frameSize = align16(16 + slotIndex * 4 +
                                   static_cast<int>(layout.savedRegisters.size() * 4));
        return layout;
    }

    const std::vector<std::string>& variableRegisters() const {
        static const std::vector<std::string> registers = {
            "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11"};
        return registers;
    }

    std::vector<std::string> usedVariableRegisters(std::size_t count) const {
        const auto& registers = variableRegisters();
        count = std::min(count, registers.size());
        return std::vector<std::string>(registers.begin(), registers.begin() + count);
    }

    static int offsetForSlot(int slotIndex) {
        return -12 - slotIndex * 4;
    }

    void collectDeclOffsets(const BlockStmt& block, std::unordered_map<const Decl*, int>& offsets,
                            std::vector<const Decl*>& declOrder, int& slotIndex) {
        for (const auto& statement : block.statements) {
            collectStmtOffsets(*statement, offsets, declOrder, slotIndex);
        }
    }

    void collectStmtOffsets(const Stmt& statement,
                            std::unordered_map<const Decl*, int>& offsets,
                            std::vector<const Decl*>& declOrder, int& slotIndex) {
        if (const auto* declStmt = dynamic_cast<const DeclStmt*>(&statement)) {
            offsets.emplace(declStmt->decl.get(), offsetForSlot(slotIndex));
            declOrder.push_back(declStmt->decl.get());
            ++slotIndex;
            return;
        }
        if (const auto* block = dynamic_cast<const BlockStmt*>(&statement)) {
            collectDeclOffsets(*block, offsets, declOrder, slotIndex);
            return;
        }
        if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&statement)) {
            collectStmtOffsets(*ifStmt->thenBranch, offsets, declOrder, slotIndex);
            if (ifStmt->elseBranch != nullptr) {
                collectStmtOffsets(*ifStmt->elseBranch, offsets, declOrder, slotIndex);
            }
            return;
        }
        if (const auto* whileStmt = dynamic_cast<const WhileStmt*>(&statement)) {
            collectStmtOffsets(*whileStmt->body, offsets, declOrder, slotIndex);
        }
    }

    struct RegisterCandidate {
        bool isParam = false;
        std::size_t paramIndex = 0;
        const Decl* decl = nullptr;
        int score = 0;
        int order = 0;
    };

    void assignHotVariableRegisters(const FuncDef& function, FunctionLayout& layout) {
        if (!options_.enableOpt) {
            return;
        }

        std::unordered_map<std::string, int> useCounts;
        countBlockUses(*function.body, useCounts, 1);

        std::vector<RegisterCandidate> candidates;
        candidates.reserve(function.params.size() + layout.declOrder.size());
        int order = 0;
        for (std::size_t i = 0; i < function.params.size(); ++i) {
            candidates.push_back(RegisterCandidate{true, i, nullptr,
                                                   useCounts[function.params[i]], order++});
        }
        for (const Decl* decl : layout.declOrder) {
            if (!decl->isConst) {
                candidates.push_back(RegisterCandidate{false, 0, decl, useCounts[decl->name],
                                                       order++});
            }
        }

        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const RegisterCandidate& lhs, const RegisterCandidate& rhs) {
                             if (lhs.score != rhs.score) {
                                 return lhs.score > rhs.score;
                             }
                             return lhs.order < rhs.order;
                         });

        const auto& registers = variableRegisters();
        std::size_t used = 0;
        for (const RegisterCandidate& candidate : candidates) {
            if (used >= registers.size() || candidate.score <= 0) {
                break;
            }
            if (candidate.isParam) {
                layout.paramRegisters[candidate.paramIndex] = registers[used++];
            } else {
                layout.declRegisters.emplace(candidate.decl, registers[used++]);
            }
        }
        layout.savedRegisters = usedVariableRegisters(used);
    }

    void countBlockUses(const BlockStmt& block, std::unordered_map<std::string, int>& counts,
                        int weight) const {
        for (const auto& statement : block.statements) {
            countStmtUses(*statement, counts, weight);
        }
    }

    void countStmtUses(const Stmt& statement, std::unordered_map<std::string, int>& counts,
                       int weight) const {
        if (const auto* block = dynamic_cast<const BlockStmt*>(&statement)) {
            countBlockUses(*block, counts, weight);
            return;
        }
        if (const auto* exprStmt = dynamic_cast<const ExprStmt*>(&statement)) {
            countExprUses(*exprStmt->expr, counts, weight);
            return;
        }
        if (const auto* assign = dynamic_cast<const AssignStmt*>(&statement)) {
            counts[assign->name] += weight * 2;
            countExprUses(*assign->value, counts, weight);
            return;
        }
        if (const auto* declStmt = dynamic_cast<const DeclStmt*>(&statement)) {
            countExprUses(*declStmt->decl->init, counts, weight);
            return;
        }
        if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&statement)) {
            countExprUses(*ifStmt->condition, counts, weight * 2);
            countStmtUses(*ifStmt->thenBranch, counts, weight);
            if (ifStmt->elseBranch != nullptr) {
                countStmtUses(*ifStmt->elseBranch, counts, weight);
            }
            return;
        }
        if (const auto* whileStmt = dynamic_cast<const WhileStmt*>(&statement)) {
            countExprUses(*whileStmt->condition, counts, weight * 8);
            countStmtUses(*whileStmt->body, counts, weight * 8);
            return;
        }
        if (const auto* ret = dynamic_cast<const ReturnStmt*>(&statement)) {
            if (ret->expr != nullptr) {
                countExprUses(*ret->expr, counts, weight);
            }
        }
    }

    void countExprUses(const Expr& expr, std::unordered_map<std::string, int>& counts,
                       int weight) const {
        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            counts[identifier->name] += weight;
            return;
        }
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            countExprUses(*unary->operand, counts, weight);
            return;
        }
        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            countExprUses(*binary->lhs, counts, weight);
            countExprUses(*binary->rhs, counts, weight);
            return;
        }
        if (const auto* call = dynamic_cast<const CallExpr*>(&expr)) {
            for (const auto& argument : call->arguments) {
                countExprUses(*argument, counts, weight);
            }
        }
    }

    void emitFunction(const FuncDef& function) {
        const auto layout = buildFunctionLayout(function);
        currentDeclOffsets_ = layout.declOffsets;
        currentDeclRegisters_ = layout.declRegisters;
        currentParamOffsets_ = layout.paramOffsets;
        currentParamRegisters_ = layout.paramRegisters;
        currentSavedRegisters_ = layout.savedRegisters;
        currentExitLabel_ = nextLabel(function.name + "_exit");
        dynamicStackDepth_ = 0;
        scopes_.clear();
        loopLabels_.clear();

        emitLine("    .globl " + function.name);
        emitLine("    .type " + function.name + ", @function");
        emitLine(function.name + ":");
        emitAdjustSp(-layout.frameSize);
        for (std::size_t i = 0; i < currentSavedRegisters_.size(); ++i) {
            emitStoreWord(currentSavedRegisters_[i], static_cast<int>(i * 4), "sp");
        }
        emitStoreWord("ra", layout.frameSize - 4, "sp");
        emitStoreWord("s0", layout.frameSize - 8, "sp");
        emitAddImmediate("s0", "sp", layout.frameSize);

        pushScope();
        for (std::size_t i = 0; i < function.params.size(); ++i) {
            const int offset = currentParamOffsets_[i];
            const std::string& reg = currentParamRegisters_[i];
            if (i < 8) {
                if (!reg.empty()) {
                    emitMove(reg, "a" + std::to_string(i));
                } else {
                    emitStoreWord("a" + std::to_string(i), offset, "s0");
                }
            } else {
                emitLoadWord("t0", static_cast<int>((i - 8) * 4), "s0");
                if (!reg.empty()) {
                    emitMove(reg, "t0");
                } else {
                    emitStoreWord("t0", offset, "s0");
                }
            }
            scopes_.back().emplace(function.params[i],
                                   Binding{Binding::Kind::LocalVar, offset, 0, reg});
        }

        emitBlock(*function.body, false);

        if (function.returnType == ValueType::Void) {
            emitLine("    li a0, 0");
        }
        emitLine(currentExitLabel_ + ":");
        for (std::size_t i = 0; i < currentSavedRegisters_.size(); ++i) {
            emitLoadWord(currentSavedRegisters_[i], static_cast<int>(i * 4), "sp");
        }
        emitLoadWord("ra", layout.frameSize - 4, "sp");
        emitLoadWord("s0", layout.frameSize - 8, "sp");
        emitAdjustSp(layout.frameSize);
        emitLine("    ret");
        emitLine("    .size " + function.name + ", .-" + function.name);

        scopes_.clear();
        currentDeclOffsets_.clear();
        currentDeclRegisters_.clear();
        currentParamOffsets_.clear();
        currentParamRegisters_.clear();
        currentSavedRegisters_.clear();
        currentExitLabel_.clear();
    }

    void pushScope() {
        scopes_.push_back({});
    }

    void popScope() {
        scopes_.pop_back();
    }

    const Binding* lookupBinding(const std::string& name) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            const auto found = it->find(name);
            if (found != it->end()) {
                return &found->second;
            }
        }

        const auto globalConst = info_.globalConsts.find(name);
        if (globalConst != info_.globalConsts.end()) {
            static Binding binding;
            binding.kind = Binding::Kind::GlobalConst;
            binding.constValue = globalConst->second;
            return &binding;
        }

        const auto globalVar = info_.globalVars.find(name);
        if (globalVar != info_.globalVars.end()) {
            static Binding binding;
            binding.kind = Binding::Kind::GlobalVar;
            binding.offset = 0;
            binding.constValue = 0;
            return &binding;
        }

        return nullptr;
    }

    void emitBlock(const BlockStmt& block, bool createScope) {
        if (createScope) {
            pushScope();
        }

        const std::vector<bool> deadAssignments =
            options_.enableOpt ? findDeadAssignments(block)
                               : std::vector<bool>(block.statements.size(), false);

        for (std::size_t i = 0; i < block.statements.size(); ++i) {
            if (deadAssignments[i]) {
                continue;
            }
            const auto& statement = block.statements[i];
            emitStmt(*statement);
            if (options_.enableOpt && stmtStopsFallthrough(*statement)) {
                break;
            }
        }

        if (createScope) {
            popScope();
        }
    }

    std::vector<bool> findDeadAssignments(const BlockStmt& block) const {
        std::vector<bool> dead(block.statements.size(), false);
        std::unordered_set<std::string> overwrittenBeforeRead;

        for (std::size_t index = block.statements.size(); index > 0; --index) {
            const Stmt& statement = *block.statements[index - 1];

            if (const auto* assign = dynamic_cast<const AssignStmt*>(&statement)) {
                if (overwrittenBeforeRead.contains(assign->name) &&
                    !exprHasCall(*assign->value)) {
                    dead[index - 1] = true;
                }
                removeExprUses(*assign->value, overwrittenBeforeRead);
                overwrittenBeforeRead.insert(assign->name);
                continue;
            }

            if (const auto* declStmt = dynamic_cast<const DeclStmt*>(&statement)) {
                removeExprUses(*declStmt->decl->init, overwrittenBeforeRead);
                overwrittenBeforeRead.erase(declStmt->decl->name);
                continue;
            }

            if (const auto* exprStmt = dynamic_cast<const ExprStmt*>(&statement)) {
                if (exprHasCall(*exprStmt->expr)) {
                    overwrittenBeforeRead.clear();
                } else {
                    removeExprUses(*exprStmt->expr, overwrittenBeforeRead);
                }
                continue;
            }

            if (const auto* ret = dynamic_cast<const ReturnStmt*>(&statement)) {
                if (ret->expr != nullptr) {
                    removeExprUses(*ret->expr, overwrittenBeforeRead);
                }
                overwrittenBeforeRead.clear();
                continue;
            }

            // Control-flow statements are barriers for this intentionally local
            // optimization. Avoid reasoning across branches or loop iterations.
            if (dynamic_cast<const IfStmt*>(&statement) != nullptr ||
                dynamic_cast<const WhileStmt*>(&statement) != nullptr ||
                dynamic_cast<const BreakStmt*>(&statement) != nullptr ||
                dynamic_cast<const ContinueStmt*>(&statement) != nullptr ||
                dynamic_cast<const BlockStmt*>(&statement) != nullptr) {
                overwrittenBeforeRead.clear();
            }
        }

        return dead;
    }

    bool exprHasCall(const Expr& expr) const {
        if (dynamic_cast<const CallExpr*>(&expr) != nullptr) {
            return true;
        }
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            return exprHasCall(*unary->operand);
        }
        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            return exprHasCall(*binary->lhs) || exprHasCall(*binary->rhs);
        }
        return false;
    }

    void removeExprUses(const Expr& expr, std::unordered_set<std::string>& names) const {
        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            names.erase(identifier->name);
            return;
        }
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            removeExprUses(*unary->operand, names);
            return;
        }
        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            removeExprUses(*binary->lhs, names);
            removeExprUses(*binary->rhs, names);
            return;
        }
        if (const auto* call = dynamic_cast<const CallExpr*>(&expr)) {
            names.clear();
            for (const auto& argument : call->arguments) {
                removeExprUses(*argument, names);
            }
        }
    }

    void emitStmt(const Stmt& stmt) {
        if (const auto* block = dynamic_cast<const BlockStmt*>(&stmt)) {
            emitBlock(*block, true);
            return;
        }

        if (dynamic_cast<const EmptyStmt*>(&stmt) != nullptr) {
            return;
        }

        if (const auto* exprStmt = dynamic_cast<const ExprStmt*>(&stmt)) {
            if (options_.enableOpt && !exprHasCall(*exprStmt->expr)) {
                return;
            }
            emitExpr(*exprStmt->expr);
            return;
        }

        if (const auto* assign = dynamic_cast<const AssignStmt*>(&stmt)) {
            if (options_.enableOpt) {
                if (emitOptimizedAssignment(*assign)) {
                    return;
                }
                if (emitOptimizedSelfAssignment(*assign)) {
                    return;
                }
                std::int32_t value = 0;
                if (tryEvaluateConstExpr(*assign->value, value)) {
                    emitLoadImmediate("a0", value);
                    emitStore(assign->name);
                    return;
                }
            }
            emitExpr(*assign->value);
            emitStore(assign->name);
            return;
        }

        if (const auto* declStmt = dynamic_cast<const DeclStmt*>(&stmt)) {
            emitDecl(*declStmt->decl);
            return;
        }

        if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&stmt)) {
            if (options_.enableOpt) {
                std::int32_t conditionValue = 0;
                if (tryEvaluateConstExpr(*ifStmt->condition, conditionValue)) {
                    if (conditionValue != 0) {
                        emitStmt(*ifStmt->thenBranch);
                    } else if (ifStmt->elseBranch != nullptr) {
                        emitStmt(*ifStmt->elseBranch);
                    }
                    return;
                }
            }

            const std::string elseLabel = nextLabel("if_else");
            const std::string endLabel = nextLabel("if_end");
            if (!emitBranchIfFalse(*ifStmt->condition, elseLabel)) {
                emitExpr(*ifStmt->condition);
                emitLine("    beqz a0, " + elseLabel);
            }
            emitStmt(*ifStmt->thenBranch);
            emitLine("    j " + endLabel);
            emitLine(elseLabel + ":");
            if (ifStmt->elseBranch != nullptr) {
                emitStmt(*ifStmt->elseBranch);
            }
            emitLine(endLabel + ":");
            return;
        }

        if (const auto* whileStmt = dynamic_cast<const WhileStmt*>(&stmt)) {
            if (options_.enableOpt) {
                std::int32_t conditionValue = 0;
                if (tryEvaluateConstExpr(*whileStmt->condition, conditionValue)) {
                    if (conditionValue == 0) {
                        return;
                    }

                    const std::string headLabel = nextLabel("while_head");
                    const std::string endLabel = nextLabel("while_end");
                    loopLabels_.push_back({headLabel, endLabel});
                    emitLine(headLabel + ":");
                    emitStmt(*whileStmt->body);
                    emitLine("    j " + headLabel);
                    emitLine(endLabel + ":");
                    loopLabels_.pop_back();
                    return;
                }
            }

            const std::string headLabel = nextLabel("while_head");
            const std::string endLabel = nextLabel("while_end");
            loopLabels_.push_back({headLabel, endLabel});
            emitLine(headLabel + ":");
            if (!emitBranchIfFalse(*whileStmt->condition, endLabel)) {
                emitExpr(*whileStmt->condition);
                emitLine("    beqz a0, " + endLabel);
            }
            emitStmt(*whileStmt->body);
            emitLine("    j " + headLabel);
            emitLine(endLabel + ":");
            loopLabels_.pop_back();
            return;
        }

        if (dynamic_cast<const BreakStmt*>(&stmt) != nullptr) {
            emitLine("    j " + loopLabels_.back().second);
            return;
        }

        if (dynamic_cast<const ContinueStmt*>(&stmt) != nullptr) {
            emitLine("    j " + loopLabels_.back().first);
            return;
        }

        if (const auto* ret = dynamic_cast<const ReturnStmt*>(&stmt)) {
            if (ret->expr != nullptr) {
                emitExpr(*ret->expr);
            } else {
                emitLine("    li a0, 0");
            }
            emitLine("    j " + currentExitLabel_);
        }
    }

    bool stmtStopsFallthrough(const Stmt& stmt) const {
        if (dynamic_cast<const ReturnStmt*>(&stmt) != nullptr ||
            dynamic_cast<const BreakStmt*>(&stmt) != nullptr ||
            dynamic_cast<const ContinueStmt*>(&stmt) != nullptr) {
            return true;
        }

        if (const auto* block = dynamic_cast<const BlockStmt*>(&stmt)) {
            for (const auto& child : block->statements) {
                if (stmtStopsFallthrough(*child)) {
                    return true;
                }
            }
            return false;
        }

        if (const auto* ifStmt = dynamic_cast<const IfStmt*>(&stmt)) {
            std::int32_t conditionValue = 0;
            if (tryEvaluateConstExpr(*ifStmt->condition, conditionValue)) {
                if (conditionValue != 0) {
                    return stmtStopsFallthrough(*ifStmt->thenBranch);
                }
                return ifStmt->elseBranch != nullptr &&
                       stmtStopsFallthrough(*ifStmt->elseBranch);
            }
            return ifStmt->elseBranch != nullptr &&
                   stmtStopsFallthrough(*ifStmt->thenBranch) &&
                   stmtStopsFallthrough(*ifStmt->elseBranch);
        }

        if (const auto* whileStmt = dynamic_cast<const WhileStmt*>(&stmt)) {
            std::int32_t conditionValue = 0;
            return tryEvaluateConstExpr(*whileStmt->condition, conditionValue) &&
                   conditionValue != 0 && stmtStopsFallthrough(*whileStmt->body);
        }

        return false;
    }

    void emitDecl(const Decl& decl) {
        const auto offsetIt = currentDeclOffsets_.find(&decl);
        if (offsetIt == currentDeclOffsets_.end()) {
            throw std::runtime_error("missing stack slot for declaration");
        }

        if (decl.isConst) {
            const std::int32_t value = evaluateConstExpr(*decl.init);
            scopes_.back().emplace(
                decl.name, Binding{Binding::Kind::LocalConst, offsetIt->second, value, {}});
            if (!options_.enableOpt) {
                emitLoadImmediate("a0", value);
                emitStoreWord("a0", offsetIt->second, "s0");
            }
            return;
        }

        std::string reg;
        const auto regIt = currentDeclRegisters_.find(&decl);
        if (regIt != currentDeclRegisters_.end()) {
            reg = regIt->second;
        }

        if (options_.enableOpt) {
            std::int32_t value = 0;
            if (tryEvaluateConstExpr(*decl.init, value)) {
                emitLoadImmediate("a0", value);
                if (!reg.empty()) {
                    emitMove(reg, "a0");
                } else {
                    emitStoreWord("a0", offsetIt->second, "s0");
                }
                scopes_.back().emplace(
                    decl.name, Binding{Binding::Kind::LocalVar, offsetIt->second, 0, reg});
                return;
            }
            if (!reg.empty()) {
                if (const auto* binary = dynamic_cast<const BinaryExpr*>(decl.init.get())) {
                    if (emitBinaryToRegister(reg, *binary)) {
                        scopes_.back().emplace(
                            decl.name,
                            Binding{Binding::Kind::LocalVar, offsetIt->second, 0, reg});
                        return;
                    }
                }
                if (canEmitSimpleExprToRegister(*decl.init)) {
                    emitSimpleExprToRegister(*decl.init, reg);
                    scopes_.back().emplace(
                        decl.name,
                        Binding{Binding::Kind::LocalVar, offsetIt->second, 0, reg});
                    return;
                }
            }
        }

        emitExpr(*decl.init);
        if (!reg.empty()) {
            emitMove(reg, "a0");
        } else {
            emitStoreWord("a0", offsetIt->second, "s0");
        }
        scopes_.back().emplace(
            decl.name, Binding{Binding::Kind::LocalVar, offsetIt->second, 0, reg});
    }

    bool tryEvaluateConstExpr(const Expr& expr, std::int32_t& value) const {
        if (const auto* literal = dynamic_cast<const IntLiteral*>(&expr)) {
            value = literal->value;
            return true;
        }

        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            const Binding* binding = lookupBinding(identifier->name);
            if (binding != nullptr &&
                (binding->kind == Binding::Kind::LocalConst ||
                 binding->kind == Binding::Kind::GlobalConst)) {
                value = binding->constValue;
                return true;
            }
            return false;
        }

        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            std::int32_t operand = 0;
            if (!tryEvaluateConstExpr(*unary->operand, operand)) {
                return false;
            }
            switch (unary->op) {
                case UnaryOp::Plus:
                    value = operand;
                    return true;
                case UnaryOp::Minus:
                    value =
                        static_cast<std::int32_t>(0U - static_cast<std::uint32_t>(operand));
                    return true;
                case UnaryOp::LogicalNot:
                    value = operand == 0 ? 1 : 0;
                    return true;
            }
        }

        const auto* binary = dynamic_cast<const BinaryExpr*>(&expr);
        if (binary == nullptr) {
            return false;
        }

        if (binary->op == BinaryOp::LogicalAnd) {
            std::int32_t lhs = 0;
            if (!tryEvaluateConstExpr(*binary->lhs, lhs)) {
                return false;
            }
            if (lhs == 0) {
                value = 0;
                return true;
            }
            std::int32_t rhs = 0;
            if (!tryEvaluateConstExpr(*binary->rhs, rhs)) {
                return false;
            }
            value = rhs != 0 ? 1 : 0;
            return true;
        }

        if (binary->op == BinaryOp::LogicalOr) {
            std::int32_t lhs = 0;
            if (!tryEvaluateConstExpr(*binary->lhs, lhs)) {
                return false;
            }
            if (lhs != 0) {
                value = 1;
                return true;
            }
            std::int32_t rhs = 0;
            if (!tryEvaluateConstExpr(*binary->rhs, rhs)) {
                return false;
            }
            value = rhs != 0 ? 1 : 0;
            return true;
        }

        std::int32_t lhs = 0;
        std::int32_t rhs = 0;
        if (!tryEvaluateConstExpr(*binary->lhs, lhs) ||
            !tryEvaluateConstExpr(*binary->rhs, rhs)) {
            return false;
        }
        switch (binary->op) {
            case BinaryOp::Add:
                value = static_cast<std::int32_t>(static_cast<std::uint32_t>(lhs) +
                                                  static_cast<std::uint32_t>(rhs));
                return true;
            case BinaryOp::Sub:
                value = static_cast<std::int32_t>(static_cast<std::uint32_t>(lhs) -
                                                  static_cast<std::uint32_t>(rhs));
                return true;
            case BinaryOp::Mul:
                value = static_cast<std::int32_t>(lhs * rhs);
                return true;
            case BinaryOp::Div:
                if (rhs == 0) {
                    return false;
                }
                value = static_cast<std::int32_t>(lhs / rhs);
                return true;
            case BinaryOp::Mod:
                if (rhs == 0) {
                    return false;
                }
                value = static_cast<std::int32_t>(lhs % rhs);
                return true;
            case BinaryOp::Less:
                value = lhs < rhs ? 1 : 0;
                return true;
            case BinaryOp::Greater:
                value = lhs > rhs ? 1 : 0;
                return true;
            case BinaryOp::LessEqual:
                value = lhs <= rhs ? 1 : 0;
                return true;
            case BinaryOp::GreaterEqual:
                value = lhs >= rhs ? 1 : 0;
                return true;
            case BinaryOp::Equal:
                value = lhs == rhs ? 1 : 0;
                return true;
            case BinaryOp::NotEqual:
                value = lhs != rhs ? 1 : 0;
                return true;
            case BinaryOp::LogicalAnd:
            case BinaryOp::LogicalOr:
                break;
        }
        return false;
    }

    std::int32_t evaluateConstExpr(const Expr& expr) const {
        std::int32_t value = 0;
        if (!tryEvaluateConstExpr(expr, value)) {
            throw std::runtime_error("expected constant expression");
        }
        return value;
    }

    void emitExpr(const Expr& expr) {
        if (options_.enableOpt) {
            std::int32_t value = 0;
            if (tryEvaluateConstExpr(expr, value)) {
                emitLoadImmediate("a0", value);
                return;
            }
        }

        if (const auto* literal = dynamic_cast<const IntLiteral*>(&expr)) {
            emitLoadImmediate("a0", literal->value);
            return;
        }

        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            emitLoad(identifier->name);
            return;
        }

        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            emitExpr(*unary->operand);
            switch (unary->op) {
                case UnaryOp::Plus:
                    break;
                case UnaryOp::Minus:
                    emitLine("    neg a0, a0");
                    break;
                case UnaryOp::LogicalNot:
                    emitLine("    seqz a0, a0");
                    break;
            }
            return;
        }

        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            if (options_.enableOpt && emitOptimizedBinary(*binary)) {
                return;
            }

            if (binary->op == BinaryOp::LogicalAnd) {
                const std::string falseLabel = nextLabel("land_false");
                const std::string endLabel = nextLabel("land_end");
                emitExpr(*binary->lhs);
                emitLine("    beqz a0, " + falseLabel);
                emitExpr(*binary->rhs);
                emitLine("    snez a0, a0");
                emitLine("    j " + endLabel);
                emitLine(falseLabel + ":");
                emitLine("    li a0, 0");
                emitLine(endLabel + ":");
                return;
            }

            if (binary->op == BinaryOp::LogicalOr) {
                const std::string trueLabel = nextLabel("lor_true");
                const std::string endLabel = nextLabel("lor_end");
                emitExpr(*binary->lhs);
                emitLine("    bnez a0, " + trueLabel);
                emitExpr(*binary->rhs);
                emitLine("    snez a0, a0");
                emitLine("    j " + endLabel);
                emitLine(trueLabel + ":");
                emitLine("    li a0, 1");
                emitLine(endLabel + ":");
                return;
            }

            emitExpr(*binary->lhs);
            pushA0();
            emitExpr(*binary->rhs);
            popToT0();
            emitBinaryRegOp(binary->op, "t0", "a0");
            return;
        }

        if (const auto* call = dynamic_cast<const CallExpr*>(&expr)) {
            if (options_.enableOpt && emitOptimizedSimpleCall(*call)) {
                return;
            }

            const std::size_t stackArgs =
                call->arguments.size() > 8 ? call->arguments.size() - 8 : 0;
            const int stackArgBytes = static_cast<int>(stackArgs * 4);
            const int padding = (16 - (dynamicStackDepth_ + stackArgBytes) % 16) % 16;
            allocateDynamicStack(padding);

            for (std::size_t i = call->arguments.size(); i > 0; --i) {
                emitExpr(*call->arguments[i - 1]);
                pushA0();
            }

            const std::size_t registerArgs = std::min<std::size_t>(8, call->arguments.size());
            for (std::size_t i = 0; i < registerArgs; ++i) {
                emitLoadWord("a" + std::to_string(i), 0, "sp");
                releaseDynamicStack(4);
            }

            emitLine("    call " + call->callee);

            releaseDynamicStack(stackArgBytes);
            releaseDynamicStack(padding);
            return;
        }
    }

    bool emitOptimizedBinary(const BinaryExpr& binary) {
        if (binary.op == BinaryOp::LogicalAnd) {
            return emitOptimizedLogicalAnd(binary);
        }

        if (binary.op == BinaryOp::LogicalOr) {
            return emitOptimizedLogicalOr(binary);
        }

        std::int32_t rhsConst = 0;
        if (tryEvaluateConstExpr(*binary.rhs, rhsConst) &&
            emitBinaryWithConst(binary.op, *binary.lhs, rhsConst, false)) {
            return true;
        }

        std::int32_t lhsConst = 0;
        if (tryEvaluateConstExpr(*binary.lhs, lhsConst) &&
            emitBinaryWithConst(binary.op, *binary.rhs, lhsConst, true)) {
            return true;
        }

        if (isLeafLikeExpr(*binary.rhs)) {
            emitExpr(*binary.lhs);
            emitMove("t3", "a0");
            emitExpr(*binary.rhs);
            emitBinaryRegOp(binary.op, "t3", "a0");
            return true;
        }

        if (isLeafLikeExpr(*binary.lhs)) {
            emitExpr(*binary.rhs);
            emitMove("t3", "a0");
            emitExpr(*binary.lhs);
            emitBinaryRegOp(binary.op, "a0", "t3");
            return true;
        }

        return false;
    }

    bool emitOptimizedLogicalAnd(const BinaryExpr& binary) {
        std::int32_t lhsConst = 0;
        if (tryEvaluateConstExpr(*binary.lhs, lhsConst)) {
            if (lhsConst == 0) {
                emitLoadImmediate("a0", 0);
            } else {
                emitExpr(*binary.rhs);
                emitLine("    snez a0, a0");
            }
            return true;
        }

        std::int32_t rhsConst = 0;
        if (tryEvaluateConstExpr(*binary.rhs, rhsConst)) {
            emitExpr(*binary.lhs);
            if (rhsConst == 0) {
                emitLoadImmediate("a0", 0);
            } else {
                emitLine("    snez a0, a0");
            }
            return true;
        }

        return false;
    }

    bool emitOptimizedLogicalOr(const BinaryExpr& binary) {
        std::int32_t lhsConst = 0;
        if (tryEvaluateConstExpr(*binary.lhs, lhsConst)) {
            if (lhsConst != 0) {
                emitLoadImmediate("a0", 1);
            } else {
                emitExpr(*binary.rhs);
                emitLine("    snez a0, a0");
            }
            return true;
        }

        std::int32_t rhsConst = 0;
        if (tryEvaluateConstExpr(*binary.rhs, rhsConst)) {
            emitExpr(*binary.lhs);
            if (rhsConst != 0) {
                emitLoadImmediate("a0", 1);
            } else {
                emitLine("    snez a0, a0");
            }
            return true;
        }

        return false;
    }

    bool emitBinaryWithConst(BinaryOp op, const Expr& otherExpr, std::int32_t constant,
                             bool constantOnLhs) {
        emitExpr(otherExpr);

        switch (op) {
            case BinaryOp::Add:
                if (!constantOnLhs && fitsI12(constant)) {
                    emitAddImmediate("a0", "a0", constant);
                } else {
                    emitLoadImmediate("t0", constant);
                    emitLine("    add a0, a0, t0");
                }
                return true;

            case BinaryOp::Sub:
                if (!constantOnLhs && constant != std::numeric_limits<std::int32_t>::min() &&
                    fitsI12(-constant)) {
                    emitAddImmediate("a0", "a0", -constant);
                } else {
                    emitLoadImmediate("t0", constant);
                    if (constantOnLhs) {
                        emitLine("    sub a0, t0, a0");
                    } else {
                        emitLine("    sub a0, a0, t0");
                    }
                }
                return true;

            case BinaryOp::Mul:
                if (constant == 1) {
                    return true;
                }
                if (constant == -1) {
                    emitLine("    neg a0, a0");
                    return true;
                }
                if (constant == 0) {
                    emitLoadImmediate("a0", 0);
                    return true;
                }
                emitLoadImmediate("t0", constant);
                if (constantOnLhs) {
                    emitLine("    mul a0, t0, a0");
                } else {
                    emitLine("    mul a0, a0, t0");
                }
                return true;

            case BinaryOp::Div:
                if (!constantOnLhs && constant == 1) {
                    return true;
                }
                emitLoadImmediate("t0", constant);
                if (constantOnLhs) {
                    emitLine("    div a0, t0, a0");
                } else {
                    emitLine("    div a0, a0, t0");
                }
                return true;

            case BinaryOp::Mod:
                emitLoadImmediate("t0", constant);
                if (constantOnLhs) {
                    emitLine("    rem a0, t0, a0");
                } else {
                    emitLine("    rem a0, a0, t0");
                }
                return true;

            case BinaryOp::Less:
                if (!constantOnLhs && fitsI12(constant)) {
                    emitLine("    slti a0, a0, " + std::to_string(constant));
                } else {
                    emitLoadImmediate("t0", constant);
                    if (constantOnLhs) {
                        emitLine("    slt a0, t0, a0");
                    } else {
                        emitLine("    slt a0, a0, t0");
                    }
                }
                return true;

            case BinaryOp::Greater:
                emitLoadImmediate("t0", constant);
                if (constantOnLhs) {
                    emitLine("    slt a0, a0, t0");
                } else {
                    emitLine("    slt a0, t0, a0");
                }
                return true;

            case BinaryOp::LessEqual:
                emitLoadImmediate("t0", constant);
                if (constantOnLhs) {
                    emitLine("    slt a0, a0, t0");
                } else {
                    emitLine("    slt a0, t0, a0");
                }
                emitLine("    xori a0, a0, 1");
                return true;

            case BinaryOp::GreaterEqual:
                if (!constantOnLhs && fitsI12(constant)) {
                    emitLine("    slti a0, a0, " + std::to_string(constant));
                    emitLine("    xori a0, a0, 1");
                } else {
                    emitLoadImmediate("t0", constant);
                    if (constantOnLhs) {
                        emitLine("    slt a0, t0, a0");
                    } else {
                        emitLine("    slt a0, a0, t0");
                    }
                    emitLine("    xori a0, a0, 1");
                }
                return true;

            case BinaryOp::Equal:
                if (constant == 0) {
                    emitLine("    seqz a0, a0");
                } else {
                    emitLoadImmediate("t0", constant);
                    emitLine("    sub t1, a0, t0");
                    emitLine("    seqz a0, t1");
                }
                return true;

            case BinaryOp::NotEqual:
                if (constant == 0) {
                    emitLine("    snez a0, a0");
                } else {
                    emitLoadImmediate("t0", constant);
                    emitLine("    sub t1, a0, t0");
                    emitLine("    snez a0, t1");
                }
                return true;

            case BinaryOp::LogicalAnd:
            case BinaryOp::LogicalOr:
                return false;
        }

        return false;
    }

    bool emitOptimizedSelfAssignment(const AssignStmt& assign) {
        const Binding* target = lookupBinding(assign.name);
        if (target == nullptr || target->kind != Binding::Kind::LocalVar ||
            target->reg.empty()) {
            return false;
        }

        const auto* binary = dynamic_cast<const BinaryExpr*>(assign.value.get());
        if (binary == nullptr) {
            return false;
        }

        const bool lhsIsTarget = isIdentifierNamed(*binary->lhs, assign.name);
        const bool rhsIsTarget = isIdentifierNamed(*binary->rhs, assign.name);

        if (lhsIsTarget) {
            return emitSelfAssignmentWithOther(target->reg, binary->op, *binary->rhs, false);
        }

        if (rhsIsTarget &&
            (binary->op == BinaryOp::Add || binary->op == BinaryOp::Mul ||
             binary->op == BinaryOp::Equal || binary->op == BinaryOp::NotEqual)) {
            return emitSelfAssignmentWithOther(target->reg, binary->op, *binary->lhs, true);
        }

        return false;
    }

    bool emitOptimizedAssignment(const AssignStmt& assign) {
        const Binding* target = lookupBinding(assign.name);
        if (target == nullptr || target->kind == Binding::Kind::LocalConst ||
            target->kind == Binding::Kind::GlobalConst) {
            return false;
        }

        const std::string destination =
            target->kind == Binding::Kind::LocalVar && !target->reg.empty() ? target->reg
                                                                            : "a0";

        if (const auto* binary = dynamic_cast<const BinaryExpr*>(assign.value.get())) {
            if (emitBinaryToRegister(destination, *binary)) {
                if (destination == "a0") {
                    emitStore(assign.name);
                }
                return true;
            }
        }

        if (canEmitSimpleExprToRegister(*assign.value)) {
            emitSimpleExprToRegister(*assign.value, destination);
            if (destination == "a0") {
                emitStore(assign.name);
            }
            return true;
        }

        return false;
    }

    bool emitBinaryToRegister(const std::string& destination, const BinaryExpr& binary) {
        if (binary.op == BinaryOp::LogicalAnd || binary.op == BinaryOp::LogicalOr ||
            !canEmitSimpleExprToRegister(*binary.lhs) ||
            !canEmitSimpleExprToRegister(*binary.rhs)) {
            return false;
        }

        std::int32_t value = 0;
        if (tryEvaluateConstExpr(binary, value)) {
            emitLoadImmediate(destination, value);
            return true;
        }

        std::int32_t rhsConst = 0;
        if (tryEvaluateConstExpr(*binary.rhs, rhsConst) &&
            emitBinaryConstToRegister(destination, binary.op, *binary.lhs, rhsConst, false)) {
            return true;
        }

        std::int32_t lhsConst = 0;
        if (tryEvaluateConstExpr(*binary.lhs, lhsConst) &&
            emitBinaryConstToRegister(destination, binary.op, *binary.rhs, lhsConst, true)) {
            return true;
        }

        const std::string lhsReg = loadSimpleOperand(*binary.lhs, "t0");
        const std::string rhsReg = loadSimpleOperand(*binary.rhs, "t1");
        emitBinaryRegOpToDest(binary.op, destination, lhsReg, rhsReg);
        return true;
    }

    bool emitBinaryConstToRegister(const std::string& destination, BinaryOp op,
                                   const Expr& otherExpr, std::int32_t constant,
                                   bool constantOnLhs) {
        if (!canEmitSimpleExprToRegister(otherExpr)) {
            return false;
        }

        const std::string otherReg = loadSimpleOperand(otherExpr, "t0");
        switch (op) {
            case BinaryOp::Add:
                if (fitsI12(constant)) {
                    emitAddImmediate(destination, otherReg, constant);
                } else {
                    emitLoadImmediate("t1", constant);
                    emitLine("    add " + destination + ", " + otherReg + ", t1");
                }
                return true;
            case BinaryOp::Sub:
                if (!constantOnLhs && constant != std::numeric_limits<std::int32_t>::min() &&
                    fitsI12(-constant)) {
                    emitAddImmediate(destination, otherReg, -constant);
                } else {
                    emitLoadImmediate("t1", constant);
                    if (constantOnLhs) {
                        emitLine("    sub " + destination + ", t1, " + otherReg);
                    } else {
                        emitLine("    sub " + destination + ", " + otherReg + ", t1");
                    }
                }
                return true;
            case BinaryOp::Mul:
                if (constant == 0) {
                    emitLoadImmediate(destination, 0);
                } else if (constant == 1) {
                    emitMove(destination, otherReg);
                } else if (constant == -1) {
                    emitLine("    neg " + destination + ", " + otherReg);
                } else {
                    emitLoadImmediate("t1", constant);
                    emitLine("    mul " + destination + ", " + otherReg + ", t1");
                }
                return true;
            case BinaryOp::Div:
                if (!constantOnLhs && constant == 1) {
                    emitMove(destination, otherReg);
                    return true;
                }
                break;
            case BinaryOp::Mod:
                if (!constantOnLhs && constant == 1) {
                    emitLoadImmediate(destination, 0);
                    return true;
                }
                break;
            case BinaryOp::Less:
                if (!constantOnLhs && fitsI12(constant)) {
                    emitLine("    slti " + destination + ", " + otherReg + ", " +
                             std::to_string(constant));
                    return true;
                }
                break;
            case BinaryOp::GreaterEqual:
                if (!constantOnLhs && fitsI12(constant)) {
                    emitLine("    slti " + destination + ", " + otherReg + ", " +
                             std::to_string(constant));
                    emitLine("    xori " + destination + ", " + destination + ", 1");
                    return true;
                }
                break;
            case BinaryOp::Equal:
                if (constant == 0) {
                    emitLine("    seqz " + destination + ", " + otherReg);
                    return true;
                }
                break;
            case BinaryOp::NotEqual:
                if (constant == 0) {
                    emitLine("    snez " + destination + ", " + otherReg);
                    return true;
                }
                break;
            case BinaryOp::Greater:
            case BinaryOp::LessEqual:
            case BinaryOp::LogicalAnd:
            case BinaryOp::LogicalOr:
                break;
        }

        emitLoadImmediate("t1", constant);
        if (constantOnLhs) {
            emitBinaryRegOpToDest(op, destination, "t1", otherReg);
        } else {
            emitBinaryRegOpToDest(op, destination, otherReg, "t1");
        }
        return true;
    }

    bool emitBranchIfFalse(const Expr& condition, const std::string& falseLabel) {
        if (canEmitSimpleExprToRegister(condition)) {
            const std::string conditionReg = loadSimpleOperand(condition, "t0");
            emitLine("    beqz " + conditionReg + ", " + falseLabel);
            return true;
        }

        const auto* binary = dynamic_cast<const BinaryExpr*>(&condition);
        if (binary == nullptr || !canEmitSimpleExprToRegister(*binary->lhs) ||
            !canEmitSimpleExprToRegister(*binary->rhs)) {
            return false;
        }

        switch (binary->op) {
            case BinaryOp::Less: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    bge " + lhs + ", " + rhs + ", " + falseLabel);
                return true;
            }
            case BinaryOp::Greater: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    bge " + rhs + ", " + lhs + ", " + falseLabel);
                return true;
            }
            case BinaryOp::LessEqual: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    blt " + rhs + ", " + lhs + ", " + falseLabel);
                return true;
            }
            case BinaryOp::GreaterEqual: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    blt " + lhs + ", " + rhs + ", " + falseLabel);
                return true;
            }
            case BinaryOp::Equal: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    bne " + lhs + ", " + rhs + ", " + falseLabel);
                return true;
            }
            case BinaryOp::NotEqual: {
                const std::string lhs = loadSimpleOperand(*binary->lhs, "t0");
                const std::string rhs = loadSimpleOperand(*binary->rhs, "t1");
                emitLine("    beq " + lhs + ", " + rhs + ", " + falseLabel);
                return true;
            }
            default:
                return false;
        }
    }

    std::string loadSimpleOperand(const Expr& expr, const std::string& scratch) {
        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            if (const Binding* binding = lookupBinding(identifier->name)) {
                if (binding->kind == Binding::Kind::LocalVar && !binding->reg.empty()) {
                    return binding->reg;
                }
            }
        }

        emitSimpleExprToRegister(expr, scratch);
        return scratch;
    }

    bool emitSelfAssignmentWithOther(const std::string& targetReg, BinaryOp op,
                                     const Expr& otherExpr, bool otherOnLhs) {
        std::int32_t constant = 0;
        if (tryEvaluateConstExpr(otherExpr, constant)) {
            switch (op) {
                case BinaryOp::Add:
                    emitAddImmediate(targetReg, targetReg, constant);
                    return true;
                case BinaryOp::Sub:
                    if (!otherOnLhs && constant != std::numeric_limits<std::int32_t>::min()) {
                        emitAddImmediate(targetReg, targetReg, -constant);
                        return true;
                    }
                    break;
                case BinaryOp::Mul:
                    if (constant == 1) {
                        return true;
                    }
                    if (constant == 0) {
                        emitLoadImmediate(targetReg, 0);
                        return true;
                    }
                    if (constant == -1) {
                        emitLine("    neg " + targetReg + ", " + targetReg);
                        return true;
                    }
                    emitLoadImmediate("t0", constant);
                    emitLine("    mul " + targetReg + ", " + targetReg + ", t0");
                    return true;
                case BinaryOp::Equal:
                case BinaryOp::NotEqual:
                    emitLoadImmediate("t0", constant);
                    emitLine("    sub t1, " + targetReg + ", t0");
                    emitLine(std::string("    ") +
                             (op == BinaryOp::Equal ? "seqz " : "snez ") +
                             targetReg + ", t1");
                    return true;
                default:
                    break;
            }
        }

        if (const std::string otherReg = directReadableRegister(otherExpr); !otherReg.empty()) {
            switch (op) {
                case BinaryOp::Add:
                    emitLine("    add " + targetReg + ", " + targetReg + ", " + otherReg);
                    return true;
                case BinaryOp::Sub:
                    if (otherOnLhs) {
                        emitLine("    sub " + targetReg + ", " + otherReg + ", " + targetReg);
                    } else {
                        emitLine("    sub " + targetReg + ", " + targetReg + ", " + otherReg);
                    }
                    return true;
                case BinaryOp::Mul:
                    emitLine("    mul " + targetReg + ", " + targetReg + ", " + otherReg);
                    return true;
                default:
                    break;
            }
        }

        switch (op) {
            case BinaryOp::Add:
                emitExpr(otherExpr);
                emitLine("    add " + targetReg + ", " + targetReg + ", a0");
                return true;
            case BinaryOp::Sub:
                emitExpr(otherExpr);
                if (otherOnLhs) {
                    emitLine("    sub " + targetReg + ", a0, " + targetReg);
                } else {
                    emitLine("    sub " + targetReg + ", " + targetReg + ", a0");
                }
                return true;
            case BinaryOp::Mul:
                emitExpr(otherExpr);
                emitLine("    mul " + targetReg + ", " + targetReg + ", a0");
                return true;
            default:
                return false;
        }
    }

    bool isIdentifierNamed(const Expr& expr, const std::string& name) const {
        const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr);
        return identifier != nullptr && identifier->name == name;
    }

    std::string directReadableRegister(const Expr& expr) const {
        const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr);
        if (identifier == nullptr) {
            return {};
        }

        const Binding* binding = lookupBinding(identifier->name);
        if (binding == nullptr || binding->kind != Binding::Kind::LocalVar) {
            return {};
        }
        return binding->reg;
    }

    bool emitOptimizedSimpleCall(const CallExpr& call) {
        if (call.arguments.size() > 8) {
            return false;
        }

        for (const auto& argument : call.arguments) {
            if (!canEmitSimpleExprToRegister(*argument)) {
                return false;
            }
        }

        for (std::size_t i = 0; i < call.arguments.size(); ++i) {
            emitSimpleExprToRegister(*call.arguments[i], "a" + std::to_string(i));
        }
        emitLine("    call " + call.callee);
        return true;
    }

    bool canEmitSimpleExprToRegister(const Expr& expr) const {
        if (dynamic_cast<const IntLiteral*>(&expr) != nullptr) {
            return true;
        }

        if (const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr)) {
            return lookupBinding(identifier->name) != nullptr;
        }

        std::int32_t ignored = 0;
        return tryEvaluateConstExpr(expr, ignored);
    }

    void emitSimpleExprToRegister(const Expr& expr, const std::string& destination) {
        std::int32_t value = 0;
        if (tryEvaluateConstExpr(expr, value)) {
            emitLoadImmediate(destination, value);
            return;
        }

        if (const auto* literal = dynamic_cast<const IntLiteral*>(&expr)) {
            emitLoadImmediate(destination, literal->value);
            return;
        }

        const auto* identifier = dynamic_cast<const IdentifierExpr*>(&expr);
        if (identifier == nullptr) {
            emitExpr(expr);
            emitMove(destination, "a0");
            return;
        }

        const Binding* binding = lookupBinding(identifier->name);
        if (binding == nullptr) {
            emitLoadImmediate(destination, 0);
            return;
        }

        switch (binding->kind) {
            case Binding::Kind::LocalVar:
                if (!binding->reg.empty()) {
                    emitMove(destination, binding->reg);
                } else {
                    emitLoadWord(destination, binding->offset, "s0");
                }
                return;
            case Binding::Kind::LocalConst:
            case Binding::Kind::GlobalConst:
                emitLoadImmediate(destination, binding->constValue);
                return;
            case Binding::Kind::GlobalVar:
                emitLine("    la t0, " + identifier->name);
                emitLine("    lw " + destination + ", 0(t0)");
                return;
        }
    }

    void emitBinaryRegOp(BinaryOp op, const std::string& lhsReg, const std::string& rhsReg) {
        emitBinaryRegOpToDest(op, "a0", lhsReg, rhsReg);
    }

    void emitBinaryRegOpToDest(BinaryOp op, const std::string& destination,
                               const std::string& lhsReg, const std::string& rhsReg) {
        switch (op) {
            case BinaryOp::Add:
                emitLine("    add " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Sub:
                emitLine("    sub " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Mul:
                emitLine("    mul " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Div:
                emitLine("    div " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Mod:
                emitLine("    rem " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Less:
                emitLine("    slt " + destination + ", " + lhsReg + ", " + rhsReg);
                return;
            case BinaryOp::Greater:
                emitLine("    slt " + destination + ", " + rhsReg + ", " + lhsReg);
                return;
            case BinaryOp::LessEqual:
                emitLine("    slt " + destination + ", " + rhsReg + ", " + lhsReg);
                emitLine("    xori " + destination + ", " + destination + ", 1");
                return;
            case BinaryOp::GreaterEqual:
                emitLine("    slt " + destination + ", " + lhsReg + ", " + rhsReg);
                emitLine("    xori " + destination + ", " + destination + ", 1");
                return;
            case BinaryOp::Equal:
                emitLine("    sub " + destination + ", " + lhsReg + ", " + rhsReg);
                emitLine("    seqz " + destination + ", " + destination);
                return;
            case BinaryOp::NotEqual:
                emitLine("    sub " + destination + ", " + lhsReg + ", " + rhsReg);
                emitLine("    snez " + destination + ", " + destination);
                return;
            case BinaryOp::LogicalAnd:
            case BinaryOp::LogicalOr:
                return;
        }
    }

    bool isLeafLikeExpr(const Expr& expr) const {
        if (dynamic_cast<const IntLiteral*>(&expr) != nullptr) {
            return true;
        }

        if (dynamic_cast<const IdentifierExpr*>(&expr) != nullptr) {
            return true;
        }

        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            return isLeafLikeExpr(*unary->operand);
        }

        return false;
    }

    void emitLoad(const std::string& name) {
        const Binding* binding = lookupBinding(name);
        if (binding == nullptr) {
            emitLoadImmediate("a0", 0);
            return;
        }

        switch (binding->kind) {
            case Binding::Kind::LocalVar:
                if (!binding->reg.empty()) {
                    emitMove("a0", binding->reg);
                    return;
                }
                emitLoadWord("a0", binding->offset, "s0");
                return;
            case Binding::Kind::LocalConst:
                emitLoadImmediate("a0", binding->constValue);
                return;
            case Binding::Kind::GlobalVar:
                emitLine("    la t0, " + name);
                emitLine("    lw a0, 0(t0)");
                return;
            case Binding::Kind::GlobalConst:
                emitLoadImmediate("a0", binding->constValue);
                return;
        }
    }

    void emitStore(const std::string& name) {
        const Binding* binding = lookupBinding(name);
        if (binding == nullptr) {
            return;
        }

        switch (binding->kind) {
            case Binding::Kind::LocalVar:
                if (!binding->reg.empty()) {
                    emitMove(binding->reg, "a0");
                    return;
                }
                emitStoreWord("a0", binding->offset, "s0");
                return;
            case Binding::Kind::GlobalVar:
                emitLine("    la t0, " + name);
                emitLine("    sw a0, 0(t0)");
                return;
            case Binding::Kind::LocalConst:
            case Binding::Kind::GlobalConst:
                return;
        }
    }

    void pushA0() {
        allocateDynamicStack(4);
        emitStoreWord("a0", 0, "sp");
    }

    void popToT0() {
        emitLoadWord("t0", 0, "sp");
        releaseDynamicStack(4);
    }

    void emitLoadImmediate(const std::string& destination, std::int32_t value) {
        emitLine("    li " + destination + ", " + std::to_string(value));
    }

    void emitMove(const std::string& destination, const std::string& source) {
        if (destination == source) {
            return;
        }
        emitLine("    mv " + destination + ", " + source);
    }

    void emitAdjustSp(int amount) {
        if (amount == 0) {
            return;
        }
        if (fitsI12(amount)) {
            emitLine("    addi sp, sp, " + std::to_string(amount));
        } else {
            emitLine("    li t2, " + std::to_string(amount));
            emitLine("    add sp, sp, t2");
        }
    }

    void emitAddImmediate(const std::string& destination, const std::string& source, int amount) {
        if (fitsI12(amount)) {
            emitLine("    addi " + destination + ", " + source + ", " +
                     std::to_string(amount));
        } else {
            emitLine("    li t2, " + std::to_string(amount));
            emitLine("    add " + destination + ", " + source + ", t2");
        }
    }

    void emitLoadWord(const std::string& destination, int offset, const std::string& base) {
        if (fitsI12(offset)) {
            emitLine("    lw " + destination + ", " + std::to_string(offset) + "(" + base + ")");
        } else {
            emitLine("    li t2, " + std::to_string(offset));
            emitLine("    add t2, " + base + ", t2");
            emitLine("    lw " + destination + ", 0(t2)");
        }
    }

    void emitStoreWord(const std::string& source, int offset, const std::string& base) {
        if (fitsI12(offset)) {
            emitLine("    sw " + source + ", " + std::to_string(offset) + "(" + base + ")");
        } else {
            emitLine("    li t2, " + std::to_string(offset));
            emitLine("    add t2, " + base + ", t2");
            emitLine("    sw " + source + ", 0(t2)");
        }
    }

    void allocateDynamicStack(int bytes) {
        if (bytes <= 0) {
            return;
        }
        emitAdjustSp(-bytes);
        dynamicStackDepth_ += bytes;
    }

    void releaseDynamicStack(int bytes) {
        if (bytes <= 0) {
            return;
        }
        emitAdjustSp(bytes);
        dynamicStackDepth_ -= bytes;
    }
};

}  // namespace

void generateRiscV(const CompUnit& program, const ProgramInfo& info,
                   const CompileOptions& options, std::ostream& output) {
    if (options.enableOpt) {
        CompileTimeEvaluator evaluator(info);
        if (const auto result = evaluator.evaluateMain()) {
            output << "    .text\n";
            output << "    .globl main\n";
            output << "    .type main, @function\n";
            output << "main:\n";
            output << "    li a0, " << *result << '\n';
            output << "    ret\n";
            output << "    .size main, .-main\n";
            return;
        }

        // Keep the IR path for straight-line and recursive programs, where
        // folding, inlining, and tail-call elimination are beneficial.  Use
        // the loop-aware backend for a control-flow graph with a back edge.
        if (!hasLoop(info)) {
            ir::IRModule module = ir::buildIR(program, info);
            ir::optimize(module);
            ir::emitRiscV(module, output);
            return;
        }
    }

    CodeGenerator generator(program, info, options, output);
    generator.run();
}

}  // namespace toyc
