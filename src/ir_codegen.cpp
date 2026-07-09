#include "ir_codegen.hpp"
#include <algorithm>
#include <ostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace toyc {
namespace ir {
namespace {

int blockIndex(const IRFunction& func, int blockId) {
    for (int i = 0; i < (int)func.blocks.size(); ++i)
        if (func.blocks[i].id == blockId) return i;
    return -1;
}

std::vector<int> linearOrder(const IRFunction& func) {
    std::vector<int> order;
    if (func.blocks.empty()) return order;
    std::unordered_set<int> visited;
    std::vector<int> stack = {0};
    while (!stack.empty()) {
        int idx = stack.back(); stack.pop_back();
        if (idx < 0 || idx >= (int)func.blocks.size()) continue;
        int id = func.blocks[idx].id;
        if (visited.count(id)) continue;
        visited.insert(id);
        order.push_back(idx);
        auto& bb = func.blocks[idx];
        for (auto it = bb.succs.rbegin(); it != bb.succs.rend(); ++it) {
            int si = blockIndex(func, *it);
            if (si >= 0 && !visited.count(func.blocks[si].id))
                stack.push_back(si);
        }
    }
    for (int i = 0; i < (int)func.blocks.size(); ++i)
        if (!visited.count(func.blocks[i].id)) order.push_back(i);
    return order;
}

// Count max local slot used in function
int countSlots(const IRFunction& func) {
    int maxSlot = 0;
    for (auto& bb : func.blocks)
        for (auto& inst : bb.insts)
            if (inst.op == Op::LoadLocal || inst.op == Op::StoreLocal)
                maxSlot = std::max(maxSlot, (int)inst.imm + 1);
    return maxSlot;
}

// Simple register allocation: assign VRegs to physical registers
struct RegInfo {
    std::unordered_map<VReg, std::string> regMap;
    std::vector<std::string> usedSaved;
    int spillCount = 0;
    std::unordered_map<VReg, int> spillMap;
};

RegInfo allocRegs(const IRFunction& func) {
    RegInfo result;
    auto order = linearOrder(func);

    // Compute live ranges
    std::unordered_map<VReg, int> firstPos, lastPos;
    int pos = 0;
    for (int idx : order) {
        for (auto& inst : func.blocks[idx].insts) {
            auto touch = [&](VReg v) {
                if (v == VREG_NONE) return;
                if (!firstPos.count(v)) firstPos[v] = pos;
                lastPos[v] = pos;
            };
            if (inst.dest != VREG_NONE) touch(inst.dest);
            touch(inst.src1); touch(inst.src2);
            for (auto a : inst.callArgs) touch(a);
            for (auto& [bid, v] : inst.phiSources) touch(v);
            ++pos;
        }
    }

    struct Interval { VReg v; int start, end; };
    std::vector<Interval> intervals;
    for (auto& [v, s] : firstPos)
        intervals.push_back({v, s, lastPos.count(v) ? lastPos[v] : s});
    std::sort(intervals.begin(), intervals.end(),
        [](auto& a, auto& b) { return a.start < b.start; });

    // Find call positions
    std::vector<int> callPos;
    pos = 0;
    for (int idx : order) {
        for (auto& inst : func.blocks[idx].insts) {
            if (inst.op == Op::Call) callPos.push_back(pos);
            ++pos;
        }
    }

    auto crossesCall = [&](int s, int e) {
        for (int cp : callPos)
            if (cp >= s && cp <= e) return true;
        return false;
    };

    std::vector<std::string> saved = {"s1","s2","s3","s4","s5","s6","s7","s8","s9","s10","s11"};
    std::vector<std::string> temps = {"t0","t1","t3","t4","t5","t6"};

    struct Active { int end; std::string reg; };
    std::vector<Active> actS, actT;
    std::unordered_set<std::string> usedS;

    for (auto& iv : intervals) {
        actS.erase(std::remove_if(actS.begin(), actS.end(),
            [&](auto& a){ return a.end < iv.start; }), actS.end());
        actT.erase(std::remove_if(actT.begin(), actT.end(),
            [&](auto& a){ return a.end < iv.start; }), actT.end());

        bool needSaved = crossesCall(iv.start, iv.end);
        bool ok = false;

        if (needSaved) {
            std::unordered_set<std::string> inUse;
            for (auto& a : actS) inUse.insert(a.reg);
            for (auto& r : saved) {
                if (!inUse.count(r)) {
                    result.regMap[iv.v] = r;
                    usedS.insert(r);
                    actS.push_back({iv.end, r});
                    ok = true; break;
                }
            }
        } else {
            std::unordered_set<std::string> inUse;
            for (auto& a : actT) inUse.insert(a.reg);
            for (auto& r : temps) {
                if (!inUse.count(r)) {
                    result.regMap[iv.v] = r;
                    actT.push_back({iv.end, r});
                    ok = true; break;
                }
            }
            if (!ok) {
                std::unordered_set<std::string> inUse2;
                for (auto& a : actS) inUse2.insert(a.reg);
                for (auto& r : saved) {
                    if (!inUse2.count(r)) {
                        result.regMap[iv.v] = r;
                        usedS.insert(r);
                        actS.push_back({iv.end, r});
                        ok = true; break;
                    }
                }
            }
        }
        if (!ok) {
            result.spillMap[iv.v] = result.spillCount++;
        }
    }
    for (auto& s2 : saved)
        if (usedS.count(s2)) result.usedSaved.push_back(s2);
    return result;
}

class Emitter {
public:
    Emitter(const IRModule& mod, std::ostream& out) : mod_(mod), out_(out) {}
    void run() {
        emitData();
        out_ << "    .text\n";
        for (auto& f : mod_.functions) emitFunc(f);
    }
private:
    const IRModule& mod_;
    std::ostream& out_;
    RegInfo alloc_;
    int frameSize_ = 0;
    int slotBase_ = 0;   // offset from sp for slot 0
    int spillBase_ = 0;  // offset from sp for spill 0

    void emitData() {
        if (mod_.globalVarOrder.empty()) return;
        out_ << "    .data\n";
        for (auto& name : mod_.globalVarOrder) {
            auto it = mod_.globalVars.find(name);
            if (it == mod_.globalVars.end()) continue;
            out_ << "    .globl " << name << "\n" << name << ":\n";
            out_ << "    .word " << it->second << "\n";
        }
    }

    void emitFunc(const IRFunction& func) {
        alloc_ = allocRegs(func);
        int nSlots = countSlots(func);
        int nSaved = (int)alloc_.usedSaved.size();
        // Frame layout: [savedRegs | ra | s0 | slots | spills | padding]
        // From sp: savedRegs at 0, ra at nSaved*4, s0 at nSaved*4+4
        // slots start at nSaved*4+8, spills after that
        int headerSize = nSaved * 4 + 8; // saved + ra + s0
        slotBase_ = headerSize;
        spillBase_ = headerSize + nSlots * 4;
        int rawSize = spillBase_ + alloc_.spillCount * 4;
        frameSize_ = (rawSize + 15) / 16 * 16;

        out_ << "    .globl " << func.name << "\n";
        out_ << "    .type " << func.name << ", @function\n";
        out_ << func.name << ":\n";
        emitAddi("sp", "sp", -frameSize_);
        emitSw("ra", nSaved * 4, "sp");
        emitSw("s0", nSaved * 4 + 4, "sp");
        for (int i = 0; i < nSaved; ++i)
            emitSw(alloc_.usedSaved[i], i * 4, "sp");
        emitAddi("s0", "sp", frameSize_);

        // Store params into slots
        for (int i = 0; i < (int)func.paramVRegs.size(); ++i) {
            VReg pv = func.paramVRegs[i];
            std::string preg = reg(pv);
            if (i < 8) {
                std::string areg = "a" + std::to_string(i);
                if (isSpilled(pv)) {
                    emitSw(areg, spillOff(pv), "sp");
                } else if (preg != areg) {
                    out_ << "    mv " << preg << ", " << areg << "\n";
                }
            } else {
                int off = frameSize_ + (i - 8) * 4;
                if (isSpilled(pv)) {
                    emitLw("t2", off, "sp");
                    emitSw("t2", spillOff(pv), "sp");
                } else {
                    emitLw(preg, off, "sp");
                }
            }
        }

        auto order = linearOrder(func);
        for (int idx : order) {
            auto& bb = func.blocks[idx];
            out_ << ".LBB_" << func.name << "_" << bb.id << ":\n";
            for (auto& inst : bb.insts) emitInst(func, inst);
        }

        out_ << ".LRET_" << func.name << ":\n";
        for (int i = 0; i < nSaved; ++i)
            emitLw(alloc_.usedSaved[i], i * 4, "sp");
        emitLw("ra", nSaved * 4, "sp");
        emitLw("s0", nSaved * 4 + 4, "sp");
        emitAddi("sp", "sp", frameSize_);
        out_ << "    ret\n";
        out_ << "    .size " << func.name << ", .-" << func.name << "\n";
    }

    bool isSpilled(VReg v) { return alloc_.spillMap.count(v); }
    int spillOff(VReg v) { return spillBase_ + alloc_.spillMap[v] * 4; }
    std::string reg(VReg v) {
        auto it = alloc_.regMap.find(v);
        return it != alloc_.regMap.end() ? it->second : "t0";
    }
    std::string load(VReg v, const std::string& scratch) {
        if (v == VREG_NONE) return scratch;
        if (isSpilled(v)) { emitLw(scratch, spillOff(v), "sp"); return scratch; }
        return reg(v);
    }
    void store(VReg v, const std::string& r) {
        if (v == VREG_NONE) return;
        if (isSpilled(v)) { emitSw(r, spillOff(v), "sp"); return; }
        std::string d = reg(v);
        if (d != r) out_ << "    mv " << d << ", " << r << "\n";
    }

    void emitInst(const IRFunction& func, const Instruction& inst) {
        switch (inst.op) {
        case Op::LoadImm: {
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    li " << d << ", " << inst.imm << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::Copy: {
            std::string s = load(inst.src1, "t0");
            store(inst.dest, s);
            break;
        }
        case Op::LoadLocal: {
            int off = slotBase_ + (int)inst.imm * 4;
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            emitLw(d, off, "sp");
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::StoreLocal: {
            int off = slotBase_ + (int)inst.imm * 4;
            std::string s = load(inst.src1, "t0");
            emitSw(s, off, "sp");
            break;
        }
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: {
            std::string l = load(inst.src1, "t0");
            std::string r = load(inst.src2, "t1");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            const char* opn = "add";
            switch (inst.op) {
                case Op::Sub: opn="sub"; break; case Op::Mul: opn="mul"; break;
                case Op::Div: opn="div"; break; case Op::Mod: opn="rem"; break;
                default: break;
            }
            out_ << "    " << opn << " " << d << ", " << l << ", " << r << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::Shl: {
            std::string l = load(inst.src1, "t0");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    slli " << d << ", " << l << ", " << inst.imm << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::Shr: {
            std::string l = load(inst.src1, "t0");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    srai " << d << ", " << l << ", " << inst.imm << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::Neg: {
            std::string s = load(inst.src1, "t0");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    neg " << d << ", " << s << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::LogicalNot: {
            std::string s = load(inst.src1, "t0");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    seqz " << d << ", " << s << "\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::Lt: case Op::Gt: case Op::Le: case Op::Ge:
        case Op::Eq: case Op::Ne: {
            std::string l = load(inst.src1, "t0");
            std::string r = load(inst.src2, "t1");
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            switch (inst.op) {
                case Op::Lt: out_<<"    slt "<<d<<", "<<l<<", "<<r<<"\n"; break;
                case Op::Gt: out_<<"    slt "<<d<<", "<<r<<", "<<l<<"\n"; break;
                case Op::Le: out_<<"    slt "<<d<<", "<<r<<", "<<l<<"\n";
                    out_<<"    xori "<<d<<", "<<d<<", 1\n"; break;
                case Op::Ge: out_<<"    slt "<<d<<", "<<l<<", "<<r<<"\n";
                    out_<<"    xori "<<d<<", "<<d<<", 1\n"; break;
                case Op::Eq: out_<<"    sub "<<d<<", "<<l<<", "<<r<<"\n";
                    out_<<"    seqz "<<d<<", "<<d<<"\n"; break;
                case Op::Ne: out_<<"    sub "<<d<<", "<<l<<", "<<r<<"\n";
                    out_<<"    snez "<<d<<", "<<d<<"\n"; break;
                default: break;
            }
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::LoadGlobal: {
            std::string d = isSpilled(inst.dest) ? "t2" : reg(inst.dest);
            out_ << "    la t0, " << inst.name << "\n";
            out_ << "    lw " << d << ", 0(t0)\n";
            if (isSpilled(inst.dest)) emitSw(d, spillOff(inst.dest), "sp");
            break;
        }
        case Op::StoreGlobal: {
            std::string s = load(inst.src1, "t0");
            out_ << "    la t1, " << inst.name << "\n";
            out_ << "    sw " << s << ", 0(t1)\n";
            break;
        }
        case Op::Call: {
            for (int i = 0; i < (int)inst.callArgs.size() && i < 8; ++i) {
                std::string s = load(inst.callArgs[i], "t0");
                std::string a = "a" + std::to_string(i);
                if (s != a) out_ << "    mv " << a << ", " << s << "\n";
            }
            if ((int)inst.callArgs.size() > 8) {
                int extra = (int)inst.callArgs.size() - 8;
                int pad = ((extra * 4 + 15) / 16) * 16;
                emitAddi("sp", "sp", -pad);
                for (int i = 8; i < (int)inst.callArgs.size(); ++i) {
                    std::string s = load(inst.callArgs[i], "t0");
                    emitSw(s, (i-8)*4, "sp");
                }
                out_ << "    call " << inst.name << "\n";
                emitAddi("sp", "sp", pad);
            } else {
                out_ << "    call " << inst.name << "\n";
            }
            if (inst.dest != VREG_NONE) store(inst.dest, "a0");
            break;
        }
        case Op::Branch: {
            std::string c = load(inst.src1, "t0");
            out_ << "    bnez " << c << ", .LBB_" << func.name
                 << "_" << inst.targetBlock << "\n";
            out_ << "    j .LBB_" << func.name << "_" << inst.falseBlock << "\n";
            break;
        }
        case Op::Jump:
            out_ << "    j .LBB_" << func.name << "_" << inst.targetBlock << "\n";
            break;
        case Op::Ret: {
            if (inst.src1 != VREG_NONE) {
                std::string s = load(inst.src1, "t0");
                if (s != "a0") out_ << "    mv a0, " << s << "\n";
            } else {
                out_ << "    li a0, 0\n";
            }
            out_ << "    j .LRET_" << func.name << "\n";
            break;
        }
        case Op::Phi: break;
        default: break;
        }
    }

    void emitAddi(const std::string& d, const std::string& s, int imm) {
        if (imm == 0 && d == s) return;
        if (imm >= -2048 && imm <= 2047)
            out_ << "    addi " << d << ", " << s << ", " << imm << "\n";
        else {
            out_ << "    li t2, " << imm << "\n";
            out_ << "    add " << d << ", " << s << ", t2\n";
        }
    }
    void emitLw(const std::string& d, int off, const std::string& base) {
        if (off >= -2048 && off <= 2047)
            out_ << "    lw " << d << ", " << off << "(" << base << ")\n";
        else {
            out_ << "    li t2, " << off << "\n";
            out_ << "    add t2, " << base << ", t2\n";
            out_ << "    lw " << d << ", 0(t2)\n";
        }
    }
    void emitSw(const std::string& s, int off, const std::string& base) {
        if (off >= -2048 && off <= 2047)
            out_ << "    sw " << s << ", " << off << "(" << base << ")\n";
        else {
            out_ << "    li t2, " << off << "\n";
            out_ << "    add t2, " << base << ", t2\n";
            out_ << "    sw " << s << ", 0(t2)\n";
        }
    }
};

}  // namespace

void emitRiscV(const IRModule& module, std::ostream& output) {
    Emitter emitter(module, output);
    emitter.run();
}

}  // namespace ir
}  // namespace toyc