#include "optimizer.hpp"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdint>

namespace toyc {
namespace ir {
namespace {

bool isTerminator(Op op) {
    return op == Op::Jump || op == Op::Branch || op == Op::Ret;
}

// Constant propagation + folding
void constProp(IRFunction& func) {
    std::unordered_map<VReg, std::int64_t> constants;
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& bb : func.blocks) {
            for (auto& inst : bb.insts) {
                if (inst.op == Op::LoadImm && inst.dest != VREG_NONE) {
                    constants[inst.dest] = inst.imm;
                    continue;
                }
                if (inst.op == Op::Copy && inst.dest != VREG_NONE) {
                    auto it = constants.find(inst.src1);
                    if (it != constants.end()) {
                        constants[inst.dest] = it->second;
                    }
                    continue;
                }
            }
        }
        for (auto& bb : func.blocks) {
            for (auto& inst : bb.insts) {
                auto tryReplace = [&](VReg& v) {
                    if (v == VREG_NONE) return;
                    // don't replace; used in fold below
                };
                (void)tryReplace;

                if (inst.dest == VREG_NONE) continue;
                if (inst.op == Op::LoadImm || inst.op == Op::Phi ||
                    inst.op == Op::Call || inst.op == Op::LoadGlobal ||
                    inst.op == Op::LoadLocal)
                    continue;

                auto l = constants.find(inst.src1);
                auto r = constants.find(inst.src2);

                if (inst.op == Op::Neg && l != constants.end()) {
                    inst.op = Op::LoadImm; inst.imm = -l->second;
                    inst.src1 = inst.src2 = VREG_NONE;
                    constants[inst.dest] = inst.imm; changed = true; continue;
                }
                if (inst.op == Op::LogicalNot && l != constants.end()) {
                    inst.op = Op::LoadImm; inst.imm = (l->second == 0) ? 1 : 0;
                    inst.src1 = inst.src2 = VREG_NONE;
                    constants[inst.dest] = inst.imm; changed = true; continue;
                }
                if (inst.src2 == VREG_NONE) continue;
                if (l == constants.end() || r == constants.end()) continue;
                std::int64_t lv = l->second, rv = r->second;
                std::int64_t result = 0;
                switch (inst.op) {
                    case Op::Add: result = (int32_t)((uint32_t)lv + (uint32_t)rv); break;
                    case Op::Sub: result = (int32_t)((uint32_t)lv - (uint32_t)rv); break;
                    case Op::Mul: result = (int32_t)(lv * rv); break;
                    case Op::Div: if (rv==0) continue; result = (int32_t)(lv / rv); break;
                    case Op::Mod: if (rv==0) continue; result = (int32_t)(lv % rv); break;
                    case Op::Lt: result = lv < rv ? 1 : 0; break;
                    case Op::Gt: result = lv > rv ? 1 : 0; break;
                    case Op::Le: result = lv <= rv ? 1 : 0; break;
                    case Op::Ge: result = lv >= rv ? 1 : 0; break;
                    case Op::Eq: result = lv == rv ? 1 : 0; break;
                    case Op::Ne: result = lv != rv ? 1 : 0; break;
                    case Op::Shl: result = (int32_t)((uint32_t)lv << (rv & 31)); break;
                    case Op::Shr: result = (int32_t)lv >> (rv & 31); break;
                    default: continue;
                }
                inst.op = Op::LoadImm; inst.imm = result;
                inst.src1 = inst.src2 = VREG_NONE;
                constants[inst.dest] = result;
                changed = true;
            }
        }
    }
}

// Copy propagation
void copyProp(IRFunction& func) {
    // Global substitution is only sound for VRegs with a single static
    // definition site. Function parameters have an implicit definition at
    // entry, so a VReg that is both a parameter and later re-assigned (e.g.
    // by tail-call elimination rewriting into the param VReg) must not be
    // treated as a safe copy source/dest, or uses before the re-assignment
    // would be incorrectly rewritten to the later value.
    std::unordered_map<VReg, int> defCount;
    for (VReg pv : func.paramVRegs) defCount[pv]++;
    for (auto& bb : func.blocks)
        for (auto& inst : bb.insts)
            if (inst.dest != VREG_NONE) defCount[inst.dest]++;

    std::unordered_map<VReg, VReg> copies;
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            if (inst.op == Op::Copy && inst.src1 != VREG_NONE &&
                defCount[inst.dest] == 1) {
                VReg src = inst.src1;
                while (copies.count(src)) src = copies[src];
                copies[inst.dest] = src;
            }
        }
    }
    auto resolve = [&](VReg& v) {
        if (v == VREG_NONE) return;
        while (copies.count(v)) v = copies[v];
    };
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            resolve(inst.src1);
            resolve(inst.src2);
            for (auto& a : inst.callArgs) resolve(a);
            for (auto& [bid, v] : inst.phiSources) resolve(v);
        }
    }
}

// Dead code elimination
void dce(IRFunction& func) {
    std::unordered_set<VReg> used;
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            if (inst.src1 != VREG_NONE) used.insert(inst.src1);
            if (inst.src2 != VREG_NONE) used.insert(inst.src2);
            for (auto a : inst.callArgs) used.insert(a);
            for (auto& [bid, v] : inst.phiSources) used.insert(v);
        }
    }
    for (auto& bb : func.blocks) {
        bb.insts.erase(
            std::remove_if(bb.insts.begin(), bb.insts.end(), [&](const Instruction& inst) {
                if (inst.dest == VREG_NONE) return false;
                if (inst.op == Op::Call || inst.op == Op::StoreGlobal ||
                    inst.op == Op::StoreLocal || inst.op == Op::LoadLocal) return false;
                if (isTerminator(inst.op)) return false;
                return !used.count(inst.dest);
            }),
            bb.insts.end());
    }
}

// Dead store elimination: remove StoreLocal that is overwritten before being read
void deadStoreElim(IRFunction& func) {
    for (auto& bb : func.blocks) {
        std::unordered_map<int, int> lastStoreIdx; // slot → index of last store
        std::vector<bool> dead(bb.insts.size(), false);
        for (int i = 0; i < (int)bb.insts.size(); ++i) {
            auto& inst = bb.insts[i];
            if (inst.op == Op::StoreLocal) {
                int slot = (int)inst.imm;
                auto it = lastStoreIdx.find(slot);
                if (it != lastStoreIdx.end()) dead[it->second] = true;
                lastStoreIdx[slot] = i;
            } else if (inst.op == Op::LoadLocal) {
                lastStoreIdx.erase((int)inst.imm);
            } else if (inst.op == Op::Call) {
                lastStoreIdx.clear();
            }
        }
        std::vector<Instruction> newInsts;
        for (int i = 0; i < (int)bb.insts.size(); ++i)
            if (!dead[i]) newInsts.push_back(std::move(bb.insts[i]));
        bb.insts = std::move(newInsts);
    }
}

// Strength reduction: mul/div by powers of 2
void strengthReduce(IRFunction& func) {
    std::unordered_map<VReg, std::int64_t> constants;
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            if (inst.op == Op::LoadImm) constants[inst.dest] = inst.imm;
        }
    }
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            if (inst.op == Op::Mul) {
                auto it = constants.find(inst.src2);
                if (it != constants.end()) {
                    int64_t v = it->second;
                    if (v > 0 && (v & (v-1)) == 0) {
                        int shift = __builtin_ctzll(v);
                        inst.op = Op::Shl;
                        inst.src2 = VREG_NONE;
                        inst.imm = shift;
                    }
                }
                it = constants.find(inst.src1);
                if (it != constants.end() && inst.op == Op::Mul) {
                    int64_t v = it->second;
                    if (v > 0 && (v & (v-1)) == 0) {
                        int shift = __builtin_ctzll(v);
                        inst.op = Op::Shl;
                        inst.src1 = inst.src2;
                        inst.src2 = VREG_NONE;
                        inst.imm = shift;
                    }
                }
            }
        }
    }
}

bool isSelfRecursive(const IRFunction& f) {
    for (auto& bb : f.blocks)
        for (auto& inst : bb.insts)
            if (inst.op == Op::Call && inst.name == f.name) return true;
    return false;
}

// Function inlining
void inlineSmallFunctions(IRModule& module) {
    std::unordered_map<std::string, int> funcIndex;
    for (int i = 0; i < (int)module.functions.size(); ++i)
        funcIndex[module.functions[i].name] = i;

    for (auto& func : module.functions) {
        bool didInline = true;
        int passes = 0;
        while (didInline && passes < 3) {
            didInline = false; ++passes;
            for (int bi = 0; bi < (int)func.blocks.size(); ++bi) {
                for (int ii = 0; ii < (int)func.blocks[bi].insts.size(); ++ii) {
                    auto& inst = func.blocks[bi].insts[ii];
                    if (inst.op != Op::Call) continue;
                    if (inst.name == func.name) continue;
                    auto fit = funcIndex.find(inst.name);
                    if (fit == funcIndex.end()) continue;
                    auto& callee = module.functions[fit->second];
                    if (isSelfRecursive(callee)) continue;
                    int totalInsts = 0;
                    for (auto& cb : callee.blocks) totalInsts += (int)cb.insts.size();
                    if (totalInsts > 40) continue;
                    if (callee.paramNames.size() != inst.callArgs.size()) continue;

                    VReg callDest = inst.dest;
                    std::vector<VReg> argVRegs = inst.callArgs;
                    std::vector<Instruction> before(func.blocks[bi].insts.begin(), func.blocks[bi].insts.begin() + ii);
                    std::vector<Instruction> after(func.blocks[bi].insts.begin() + ii + 1, func.blocks[bi].insts.end());

                    int blockOffset = (int)func.blocks.size();
                    int vregOffset = func.nextVReg;
                    func.nextVReg += callee.nextVReg;
                    int numCalleeBlocks = (int)callee.blocks.size();

                    // Compute slot offset for local variable remapping
                    int callerMaxSlot = 0;
                    for (auto& b : func.blocks)
                        for (auto& i2 : b.insts)
                            if (i2.op == Op::LoadLocal || i2.op == Op::StoreLocal)
                                callerMaxSlot = std::max(callerMaxSlot, (int)i2.imm + 1);
                    int slotOffset = callerMaxSlot;

                    func.blocks.reserve(func.blocks.size() + numCalleeBlocks + 1);
                    for (int ci = 0; ci < numCalleeBlocks; ++ci) {
                        int newId = func.nextBlockId++;
                        func.blocks.push_back({newId, {}, {}, {}});
                    }

                    auto mapVReg = [&](VReg v) -> VReg {
                        if (v == VREG_NONE) return VREG_NONE;
                        return v + vregOffset;
                    };

                    int contBlock = func.nextBlockId++;
                    func.blocks.push_back({contBlock, {}, {}, {}});

                    VReg retVReg = func.newVReg();

                    for (int ci = 0; ci < numCalleeBlocks; ++ci) {
                        auto& src = callee.blocks[ci];
                        auto& dst = func.blocks[blockOffset + ci];
                        for (auto& si : src.insts) {
                            Instruction ni = si;
                            ni.dest = mapVReg(ni.dest);
                            ni.src1 = mapVReg(ni.src1);
                            ni.src2 = mapVReg(ni.src2);
                            for (auto& a : ni.callArgs) a = mapVReg(a);
                            for (auto& [bid, v] : ni.phiSources) {
                                bid += blockOffset;
                                v = mapVReg(v);
                            }
                            if (ni.targetBlock >= 0) ni.targetBlock += blockOffset;
                            if (ni.falseBlock >= 0) ni.falseBlock += blockOffset;
                            if (ni.op == Op::LoadLocal || ni.op == Op::StoreLocal)
                                ni.imm += slotOffset;
                            if (ni.op == Op::Ret) {
                                VReg rv = ni.src1;
                                ni.op = Op::Copy; ni.dest = retVReg;
                                ni.src1 = rv; ni.src2 = VREG_NONE;
                                dst.insts.push_back(ni);
                                Instruction jmp{};
                                jmp.op = Op::Jump; jmp.targetBlock = contBlock;
                                dst.insts.push_back(jmp);
                            } else {
                                dst.insts.push_back(ni);
                            }
                        }
                    }

                    int inlineEntry = blockOffset;
                    std::vector<Instruction> prefix;
                    for (int pi = 0; pi < (int)callee.paramVRegs.size(); ++pi) {
                        Instruction cp{};
                        cp.op = Op::Copy;
                        cp.dest = callee.paramVRegs[pi] + vregOffset;
                        cp.src1 = argVRegs[pi];
                        prefix.push_back(cp);
                    }
                    auto& entryB = func.blocks[inlineEntry];
                    entryB.insts.insert(entryB.insts.begin(), prefix.begin(), prefix.end());

                    Instruction jmpInline{};
                    jmpInline.op = Op::Jump; jmpInline.targetBlock = inlineEntry;
                    before.push_back(jmpInline);
                    func.blocks[bi].insts = std::move(before);

                    auto& contBB = func.blocks.back();
                    Instruction cpRet{};
                    cpRet.op = Op::Copy; cpRet.dest = callDest; cpRet.src1 = retVReg;
                    contBB.insts.push_back(cpRet);
                    for (auto& ai : after) contBB.insts.push_back(std::move(ai));

                    didInline = true; break;
                }
                if (didInline) break;
            }
        }
    }
    for (auto& func2 : module.functions) {
        for (auto& bb : func2.blocks) { bb.preds.clear(); bb.succs.clear(); }
        for (int i = 0; i < (int)func2.blocks.size(); ++i) {
            auto& bb = func2.blocks[i];
            for (auto& inst : bb.insts) {
                if (inst.op == Op::Jump && inst.targetBlock >= 0) {
                    bb.succs.push_back(inst.targetBlock);
                    for (auto& tb : func2.blocks)
                        if (tb.id == inst.targetBlock) { tb.preds.push_back(bb.id); break; }
                } else if (inst.op == Op::Branch) {
                    for (int t : {inst.targetBlock, inst.falseBlock}) {
                        if (t < 0) continue;
                        bb.succs.push_back(t);
                        for (auto& tb : func2.blocks)
                            if (tb.id == t) { tb.preds.push_back(bb.id); break; }
                    }
                }
            }
        }
    }
}

// Remove unreachable blocks
void removeUnreachable(IRFunction& func) {
    if (func.blocks.empty()) return;
    std::unordered_set<int> reachable;
    std::vector<int> worklist = {func.blocks[0].id};
    while (!worklist.empty()) {
        int id = worklist.back(); worklist.pop_back();
        if (reachable.count(id)) continue;
        reachable.insert(id);
        for (auto& bb : func.blocks) {
            if (bb.id == id) {
                for (int s : bb.succs) worklist.push_back(s);
                break;
            }
        }
    }
    func.blocks.erase(
        std::remove_if(func.blocks.begin(), func.blocks.end(),
            [&](const BasicBlock& bb) { return !reachable.count(bb.id); }),
        func.blocks.end());
}

// Tail recursion elimination
void tailRecElim(IRFunction& func) {
    if (func.blocks.empty()) return;
    for (auto& bb : func.blocks) {
        if (bb.insts.size() < 2) continue;
        int n = (int)bb.insts.size();
        for (int i = 0; i + 1 < n; ++i) {
            auto& ci = bb.insts[i];
            if (ci.op != Op::Call || ci.name != func.name) continue;
            bool isTail = true;
            VReg retVal = ci.dest;
            for (int j = i + 1; j < n; ++j) {
                auto& nj = bb.insts[j];
                if (nj.op == Op::Copy && nj.src1 == retVal) {
                    retVal = nj.dest;
                } else if (nj.op == Op::Ret) {
                    break;
                } else { isTail = false; break; }
            }
            if (!isTail) continue;
            std::vector<Instruction> newInsts(bb.insts.begin(), bb.insts.begin() + i);
            for (int pi = 0; pi < (int)func.paramVRegs.size() && pi < (int)ci.callArgs.size(); ++pi) {
                Instruction cp{}; cp.op = Op::Copy;
                cp.dest = func.paramVRegs[pi]; cp.src1 = ci.callArgs[pi];
                newInsts.push_back(cp);
            }
            Instruction jmp{}; jmp.op = Op::Jump;
            jmp.targetBlock = func.blocks[0].id;
            newInsts.push_back(jmp);
            bb.insts = std::move(newInsts);
            break;
        }
    }
}

// Mem2reg: eliminate redundant LoadLocal/StoreLocal
// Phase 1: intra-block forwarding
// Phase 2: single-predecessor forwarding (iterative)
void mem2reg(IRFunction& func) {
    // Phase 1: intra-block
    for (auto& bb : func.blocks) {
        std::unordered_map<int, VReg> slotValue;
        std::vector<Instruction> newInsts;
        for (auto& inst : bb.insts) {
            if (inst.op == Op::StoreLocal) {
                slotValue[(int)inst.imm] = inst.src1;
                newInsts.push_back(inst);
            } else if (inst.op == Op::LoadLocal) {
                auto it = slotValue.find((int)inst.imm);
                if (it != slotValue.end()) {
                    Instruction cp{};
                    cp.op = Op::Copy;
                    cp.dest = inst.dest;
                    cp.src1 = it->second;
                    newInsts.push_back(cp);
                } else {
                    slotValue[(int)inst.imm] = inst.dest;
                    newInsts.push_back(inst);
                }
            } else if (inst.op == Op::Call) {
                slotValue.clear();
                newInsts.push_back(inst);
            } else {
                newInsts.push_back(inst);
            }
        }
        bb.insts = std::move(newInsts);
    }

    // Phase 2: for blocks with single predecessor, forward stores from pred
    // Build block index
    std::unordered_map<int, int> idToIdx;
    for (int i = 0; i < (int)func.blocks.size(); ++i)
        idToIdx[func.blocks[i].id] = i;

    // Rebuild predecessor/successor info
    for (auto& bb : func.blocks) { bb.preds.clear(); bb.succs.clear(); }
    for (auto& bb : func.blocks) {
        for (auto& inst : bb.insts) {
            if (inst.op == Op::Jump && inst.targetBlock >= 0) {
                bb.succs.push_back(inst.targetBlock);
            } else if (inst.op == Op::Branch) {
                if (inst.targetBlock >= 0) bb.succs.push_back(inst.targetBlock);
                if (inst.falseBlock >= 0) bb.succs.push_back(inst.falseBlock);
            }
        }
        for (int s : bb.succs) {
            auto it = idToIdx.find(s);
            if (it != idToIdx.end())
                func.blocks[it->second].preds.push_back(bb.id);
        }
    }

    // Compute exit slot values for each block
    // (last StoreLocal value per slot before block ends, or from LoadLocal)
    bool changed = true;
    int entryBlockId = func.blocks[0].id;
    std::unordered_map<int, std::unordered_map<int, VReg>> blockExitSlots;
    while (changed) {
        changed = false;
        for (auto& bb : func.blocks) {
            std::unordered_map<int, VReg> slotVal;
            // If single predecessor, start from pred's exit values.
            // The entry block has an implicit predecessor (the caller)
            // that never shows up in preds, so it must never be treated
            // as having a known incoming slot state.
            if (bb.id != entryBlockId && bb.preds.size() == 1) {
                auto it = blockExitSlots.find(bb.preds[0]);
                if (it != blockExitSlots.end()) slotVal = it->second;
            }
            for (auto& inst : bb.insts) {
                if (inst.op == Op::StoreLocal) {
                    slotVal[(int)inst.imm] = inst.src1;
                } else if (inst.op == Op::LoadLocal) {
                    slotVal[(int)inst.imm] = inst.dest;
                } else if (inst.op == Op::Call) {
                    slotVal.clear();
                }
            }
            if (blockExitSlots[bb.id] != slotVal) {
                blockExitSlots[bb.id] = slotVal;
                changed = true;
            }
        }
    }

    // Now use entry values to forward loads at block start
    for (auto& bb : func.blocks) {
        if (bb.id == entryBlockId) continue;
        if (bb.preds.size() != 1) continue;
        auto predIt = blockExitSlots.find(bb.preds[0]);
        if (predIt == blockExitSlots.end()) continue;
        auto& predExit = predIt->second;
        std::vector<Instruction> newInsts;
        std::unordered_map<int, VReg> curVal = predExit;
        for (auto& inst : bb.insts) {
            if (inst.op == Op::LoadLocal) {
                auto it = curVal.find((int)inst.imm);
                if (it != curVal.end()) {
                    Instruction cp{};
                    cp.op = Op::Copy;
                    cp.dest = inst.dest;
                    cp.src1 = it->second;
                    newInsts.push_back(cp);
                    curVal[(int)inst.imm] = inst.dest;
                } else {
                    curVal[(int)inst.imm] = inst.dest;
                    newInsts.push_back(inst);
                }
            } else if (inst.op == Op::StoreLocal) {
                curVal[(int)inst.imm] = inst.src1;
                newInsts.push_back(inst);
            } else if (inst.op == Op::Call) {
                curVal.clear();
                newInsts.push_back(inst);
            } else {
                newInsts.push_back(inst);
            }
        }
        bb.insts = std::move(newInsts);
    }
}

}  // namespace

void optimize(IRModule& module) {
    inlineSmallFunctions(module);
    for (auto& func : module.functions) {
        for (int iter = 0; iter < 3; ++iter) {
            mem2reg(func);
            deadStoreElim(func);
            constProp(func);
            copyProp(func);
            dce(func);
            strengthReduce(func);
        }
        tailRecElim(func);
        mem2reg(func);
        deadStoreElim(func);
        constProp(func);
        copyProp(func);
        dce(func);
    }
}

}  // namespace ir
}  // namespace toyc