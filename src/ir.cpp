#include "ir.hpp"

namespace toyc {
namespace ir {

int IRFunction::addBlock() {
    int id = nextBlockId++;
    blocks.push_back(BasicBlock{id, {}, {}, {}});
    return id;
}

}  // namespace ir
}  // namespace toyc
