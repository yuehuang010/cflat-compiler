#include "MainListener.h"
#include "MainListener_ExpressionsShared.h"
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/ConstantRange.h>
#include <llvm/IR/IntrinsicInst.h>
#include <compare>
#include <map>
#include <set>

// The loads a call hands back as the by-value copy of argument `index` (a same-typed struct). An in-place
// argument is a caller copy slot: the copy's stored load is the source.
static std::vector<llvm::LoadInst*> ArgumentSourceLoads(llvm::CallBase* call, unsigned index, llvm::Type* type)
{
    std::vector<llvm::LoadInst*> loads;
    if (index >= call->arg_size()) return loads;
    llvm::Value* arg = call->getArgOperand(index);
    if (arg->getType() == type)
    {
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arg)) loads.push_back(load);
        return loads;
    }
    auto* copySlot = llvm::dyn_cast<llvm::AllocaInst>(arg);
    if (copySlot == nullptr) return loads;
    for (auto* user : copySlot->users())
        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            store != nullptr && store->getPointerOperand() == copySlot)
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
                load != nullptr && load->getType() == type)
                loads.push_back(load);
    return loads;
}

void MainListener::RecordReturnedStructFrameCandidate(LLVMBackend* compiler,
    antlr4::ParserRuleContext* errCtx, const LLVMBackend::NamedVariable& returnNV)
{
    auto* returned = compiler->builder->GetInsertBlock() != nullptr
        ? compiler->builder->GetInsertBlock()->getTerminatorOrNull() : nullptr;
    if (!llvm::isa_and_nonnull<llvm::ReturnInst>(returned)) return;
    ReturnedStructFrameCandidate candidate{
        errCtx, returnNV, llvm::cast<llvm::ReturnInst>(returned), {} };
    auto recordNames = [&](const auto& variables) {
        for (const auto& [key, nv] : variables)
            for (llvm::Value* value : { nv.Storage, nv.Primary })
                if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(value))
                    candidate.RootNames.emplace(
                        std::to_string(reinterpret_cast<uintptr_t>(alloca)),
                        nv.TypeAndValue.VariableName.empty() ? key : nv.TypeAndValue.VariableName);
    };
    for (const auto& scope : compiler->stackNamedVariable)
    {
        recordNames(scope.namedVariable);
        recordNames(scope.functionArgument);
    }
    returnedStructFrameCandidates_[compiler->currentFunction].push_back(std::move(candidate));
}

void MainListener::CheckReturnedStructFramePointerFields(
    LLVMBackend* compiler, llvm::Function* function)
{
    if (compiler == nullptr || function == nullptr) return;
    auto candidates = returnedStructFrameCandidates_.find(function);
    if (candidates == returnedStructFrameCandidates_.end() || candidates->second.empty()) return;

    using Roots = std::set<std::string>;
    using State = std::unordered_map<std::string, Roots>;
    // A native NRVO local is the hidden result slot itself.
    auto IsStructRetArgument = [](const llvm::Value* value) {
        auto* argument = llvm::dyn_cast_or_null<llvm::Argument>(value);
        return argument != nullptr && argument->hasStructRetAttr();
    };
    std::string resultSlotKey;
    for (llvm::Argument& argument : function->args())
        if (argument.hasStructRetAttr())
            resultSlotKey = std::to_string(reinterpret_cast<uintptr_t>(&argument));
    constexpr int64_t AnyIndex = std::numeric_limits<int64_t>::min();
    constexpr int64_t GepBoundary = std::numeric_limits<int64_t>::max();
    auto slotPath = [&](llvm::Value* storage, std::string& root,
                       std::vector<int64_t>& indices) -> bool {
        std::function<bool(llvm::Value*)> walk = [&](llvm::Value* current) {
            current = current->stripPointerCasts();
            if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(current))
            {
                root = std::to_string(reinterpret_cast<uintptr_t>(alloca));
                return true;
            }
            // The hidden result slot is this frame's own returned object (a native NRVO local).
            if (IsStructRetArgument(current))
            {
                root = std::to_string(reinterpret_cast<uintptr_t>(current));
                return true;
            }
            // `hp.v` with every reaching store of `hp` naming the same `&h` (hp only read / written through) is `h.v`.
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
            {
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                // Cheap first: only a pointer local that is ever handed a local's address (not `this`).
                const bool holdsLocal = slot != nullptr && std::any_of(slot->user_begin(), slot->user_end(),
                    [&](llvm::User* user) {
                        auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        return store != nullptr && store->getPointerOperand() == slot
                            && (llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(store->getValueOperand()))
                                || IsStructRetArgument(llvm::getUnderlyingObject(store->getValueOperand())));
                    });
                std::vector<llvm::Value*> reaching;
                if (!holdsLocal || !IsAddressOnlyPointerSlot(slot)
                    || !ReachingPointerSlotStores(slot, load->getParent(), load, reaching) || reaching.empty())
                    return false;
                std::string firstRoot;
                std::vector<int64_t> firstIndices;
                for (size_t i = 0; i < reaching.size(); ++i)
                {
                    root.clear();
                    indices.clear();
                    if (!walk(reaching[i])) return false;
                    if (i == 0) { firstRoot = root; firstIndices = indices; }
                    else if (root != firstRoot || indices != firstIndices) return false;
                }
                root = firstRoot;
                indices = firstIndices;
                return true;
            }
            auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current);
            if (gep == nullptr || !walk(gep->getPointerOperand())) return false;
            if (!indices.empty()) indices.push_back(GepBoundary);
            for (auto it = gep->idx_begin(); it != gep->idx_end(); ++it)
            {
                auto* constant = llvm::dyn_cast<llvm::ConstantInt>(it->get());
                indices.push_back(constant == nullptr ? AnyIndex : constant->getSExtValue());
            }
            return true;
        };
        return storage != nullptr && walk(storage);
    };
    std::unordered_map<std::string, llvm::AllocaInst*> allocas;
    auto rootNameFor = [&](const std::string& root,
                           const std::unordered_map<std::string, std::string>& names) {
        if (auto name = names.find(root); name != names.end()) return name->second;
        auto found = allocas.find(root);
        if (found == allocas.end()) return std::string("<local>");
        llvm::AllocaInst* alloca = found->second;
        std::string name = alloca->getName().empty() ? "<local>" : alloca->getName().str();
        for (const auto& scope : compiler->stackNamedVariable)
        {
            auto findName = [&](const auto& variables) {
                for (const auto& [key, nv] : variables)
                    if (nv.Storage == alloca || nv.Primary == alloca)
                    {
                        name = nv.TypeAndValue.VariableName.empty() ? key : nv.TypeAndValue.VariableName;
                        return true;
                    }
                return false;
            };
            if (findName(scope.namedVariable) || findName(scope.functionArgument)) break;
        }
        return name;
    };
    for (llvm::BasicBlock& block : *function)
        for (llvm::Instruction& instruction : block)
            if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction))
            {
                const std::string key = std::to_string(reinterpret_cast<uintptr_t>(alloca));
                allocas.emplace(key, alloca);
            }
    auto makeKey = [](const std::string& root, const std::vector<int64_t>& indices) {
        std::string key = root + "/";
        for (int64_t index : indices)
            key += std::to_string(index) + "/";
        return key;
    };
    auto pointerRoots = [&](llvm::Value* pointer, const State& state) {
        Roots roots;
        std::unordered_set<llvm::Value*> seen;
        std::function<void(llvm::Value*)> walk = [&](llvm::Value* current) {
            if (current == nullptr || !current->getType()->isPointerTy()) return;
            current = current->stripPointerCasts();
            if (!seen.insert(current).second) return;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
            {
                std::string root;
                std::vector<int64_t> indices;
                if (slotPath(load->getPointerOperand(), root, indices))
                {
                    auto found = state.find(makeKey(root, indices));
                    if (found != state.end()) roots.insert(found->second.begin(), found->second.end());
                }
                return;
            }
            if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(current))
            {
                if (PointsIntoStackFrame(current))
                    roots.insert(std::to_string(reinterpret_cast<uintptr_t>(alloca)));
                return;
            }
            // Tracked so a write through its escaped address clears it; never reported (below).
            if (IsStructRetArgument(current))
            {
                roots.insert(resultSlotKey);
                return;
            }
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
            {
                walk(gep->getPointerOperand());
                return;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                walk(select->getTrueValue());
                walk(select->getFalseValue());
                return;
            }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                for (llvm::Value* incoming : phi->incoming_values()) walk(incoming);
                return;
            }
            // A call relaying a borrow of its argument (`h.v = idv(m);`), per the callee summary.
            auto* call = llvm::dyn_cast<llvm::CallBase>(current);
            std::vector<std::pair<unsigned, unsigned>> borrowed;
            if (call != nullptr && call->getCalledFunction() != nullptr
                && compiler->ReturnBorrowedArguments(call->getCalledFunction(), borrowed))
                for (const auto& [index, dereferences] : borrowed)
                    if (dereferences == 0 && index < call->arg_size()) walk(call->getArgOperand(index));
        };
        if (PointsIntoStackFrame(pointer) || llvm::isa<llvm::CallBase>(pointer->stripPointerCasts())
            || IsStructRetArgument(llvm::getUnderlyingObject(pointer)))
            walk(pointer);
        else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(pointer->stripPointerCasts()))
        {
            std::string root;
            std::vector<int64_t> indices;
            if (slotPath(load->getPointerOperand(), root, indices))
            {
                auto found = state.find(makeKey(root, indices));
                if (found != state.end()) roots.insert(found->second.begin(), found->second.end());
            }
        }
        return roots;
    };
    // A key drops the zero-index GEPs it was reached through, so its indices can name the wrong
    // field (`o.h.v` with `h` at offset 0); the store's byte offset names it unambiguously.
    std::unordered_map<std::string, llvm::Value*> storeAddresses;
    const llvm::DataLayout& layout = compiler->module->getDataLayout();
    std::function<std::string(llvm::StructType*, int64_t)> pointerFieldAt =
        [&](llvm::StructType* structure, int64_t at) -> std::string {
            auto nested = std::find_if(compiler->dataStructures.begin(), compiler->dataStructures.end(),
                [&](const auto& entry) { return entry.second.StructType == structure; });
            if (nested == compiler->dataStructures.end() || structure->isOpaque()) return {};
            const llvm::StructLayout* structLayout = layout.getStructLayout(structure);
            if (at < 0 || (uint64_t)at >= structLayout->getSizeInBytes()) return {};
            const unsigned index = structLayout->getElementContainingOffset((uint64_t)at);
            if (index >= nested->second.StructFields.size()) return {};
            llvm::Type* fieldType = structure->getElementType(index);
            int64_t inner = at - (int64_t)structLayout->getElementOffset(index);
            while (auto* array = llvm::dyn_cast<llvm::ArrayType>(fieldType))
            {
                const int64_t stride = (int64_t)layout.getTypeAllocSize(array->getElementType());
                if (stride <= 0) return {};
                inner %= stride;
                fieldType = array->getElementType();
            }
            const std::string& component = nested->second.StructFields[index].VariableName;
            if (fieldType->isPointerTy()) return inner == 0 ? component : std::string();
            auto* child = llvm::dyn_cast<llvm::StructType>(fieldType);
            const std::string rest = child != nullptr ? pointerFieldAt(child, inner) : std::string();
            return rest.empty() ? std::string() : component + "." + rest;
        };
    auto merge = [](State& into, const State& from) {
        bool changed = false;
        for (const auto& [key, names] : from)
            for (const auto& name : names)
                changed |= into[key].insert(name).second;
        return changed;
    };
    auto transfer = [&](llvm::Instruction& instruction, State& state) {
        auto escape = [&](llvm::Value* pointer) {
            Roots escaped = pointerRoots(pointer, state);
            if (escaped.empty()) return;
            for (auto it = state.begin(); it != state.end();)
            {
                bool drop = false;
                for (const auto& name : escaped)
                {
                    if (it->second.contains(name) || it->first.starts_with(name + "/"))
                    { drop = true; break; }
                }
                if (drop) it = state.erase(it); else ++it;
            }
        };
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
        {
            const State before = state;
            for (llvm::Value* arg : call->args())
                if (arg->getType()->isPointerTy()) escape(arg);
            // A native struct built by a call in its hidden result slot (`H h2 = idH(h);`) copies a
            // same-typed by-value argument it may return, as the by-value aggregate store below.
            unsigned sretIndex = 0;
            llvm::Type* built = SretCallResultType(call, sretIndex);
            std::string destRoot;
            std::vector<int64_t> destIndices;
            std::vector<unsigned> carried;
            if (built == nullptr || !slotPath(call->getArgOperand(sretIndex), destRoot, destIndices)) return;
            StructReturnMayReturnArguments(call, carried);
            const std::string dest = makeKey(destRoot, destIndices);
            for (unsigned index : carried)
                for (llvm::LoadInst* argument : ArgumentSourceLoads(call, index, built))
                {
                    std::string sourceRoot;
                    std::vector<int64_t> sourceIndices;
                    if (!slotPath(argument->getPointerOperand(), sourceRoot, sourceIndices)) continue;
                    const std::string source = makeKey(sourceRoot, sourceIndices);
                    for (const auto& [key, roots] : before)
                        if (key.starts_with(source))
                            state[dest + key.substr(source.size())].insert(roots.begin(), roots.end());
                }
            return;
        }
        auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
        if (store == nullptr) return;
        std::string destRoot;
        std::vector<int64_t> destIndices;
        if (!slotPath(store->getPointerOperand(), destRoot, destIndices))
        {
            // A write through an unknown pointer may overwrite whatever that pointer reaches.
            escape(store->getPointerOperand());
            if (store->getValueOperand()->getType()->isPointerTy()) escape(store->getValueOperand());
            return;
        }
        const std::string dest = makeKey(destRoot, destIndices);
        llvm::Value* stored = store->getValueOperand();
        if (stored->getType()->isPointerTy())
        {
            storeAddresses[dest] = store->getPointerOperand();
            std::string storedRoot;
            std::vector<int64_t> storedIndices;
            auto storedBase = slotPath(stored, storedRoot, storedIndices)
                ? allocas.find(storedRoot) : allocas.end();
            bool pointsAtEscapingLocal = storedBase != allocas.end()
                && (storedBase->second->getAllocatedType()->isAggregateType()
                    || storedBase->second->getAllocatedType()->isPointerTy());
            auto* destAlloca = llvm::dyn_cast<llvm::AllocaInst>(
                store->getPointerOperand()->stripPointerCasts());
            const bool bindsPointerLocal = destAlloca != nullptr
                && destAlloca->getAllocatedType()->isPointerTy();
            // An address-only `H* hp = &h;` is an alias slotPath resolves, not an escape.
            if (bindsPointerLocal && pointsAtEscapingLocal && !IsAddressOnlyPointerSlot(destAlloca))
                escape(stored);
            if (bindsPointerLocal) state.erase(dest);
            if (!bindsPointerLocal
                && destIndices.end() != std::find(destIndices.begin(), destIndices.end(), AnyIndex))
            {
                Roots roots = pointerRoots(stored, state);
                if (!roots.empty()) state[dest].insert(roots.begin(), roots.end());
                return;
            }
            else if (!bindsPointerLocal) state.erase(dest);
            Roots roots = pointerRoots(stored, state);
            if (!roots.empty()) state[dest] = std::move(roots);
            return;
        }
        if (!stored->getType()->isAggregateType()) return;
        State before = state;
        // A key reached through a zero-index GEP shares its prefix with the field at offset 0: a
        // pointer field whose recorded store lies outside the bytes written here survives it.
        llvm::APInt storeAt(layout.getIndexTypeSizeInBits(store->getPointerOperand()->getType()), 0);
        const llvm::Value* storeBase = store->getPointerOperand()->stripAndAccumulateConstantOffsets(
            layout, storeAt, true);
        const int64_t storeSize = (int64_t)layout.getTypeStoreSize(stored->getType()).getFixedValue();
        auto outsideStore = [&](const std::string& key) {
            auto address = storeAddresses.find(key);
            if (address == storeAddresses.end()) return false;
            llvm::APInt at(layout.getIndexTypeSizeInBits(address->second->getType()), 0);
            if (address->second->stripAndAccumulateConstantOffsets(layout, at, true) != storeBase) return false;
            const int64_t field = at.getSExtValue();
            return field + (int64_t)layout.getPointerSize() <= storeAt.getSExtValue()
                || field >= storeAt.getSExtValue() + storeSize;
        };
        for (auto it = state.begin(); it != state.end();)
            if (it->first.starts_with(dest) && !outsideStore(it->first)) it = state.erase(it);
            else ++it;
        std::vector<llvm::LoadInst*> sources;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(stored)) sources.push_back(load);
        // A struct built by a call (`H h2 = idH(h);`) copies a same-typed by-value argument it may return.
        std::vector<unsigned> carried;
        auto* call = llvm::dyn_cast<llvm::CallBase>(stored);
        if (call != nullptr) StructReturnMayReturnArguments(call, carried);
        if (call != nullptr)
            for (unsigned index : carried)
                for (llvm::LoadInst* argument : ArgumentSourceLoads(call, index, stored->getType()))
                    sources.push_back(argument);
        State copied;
        for (llvm::LoadInst* load : sources)
        {
            std::string sourceRoot;
            std::vector<int64_t> sourceIndices;
            if (!slotPath(load->getPointerOperand(), sourceRoot, sourceIndices)) continue;
            const std::string source = makeKey(sourceRoot, sourceIndices);
            for (const auto& [key, roots] : before)
                if (key.starts_with(source))
                    copied[dest + key.substr(source.size())].insert(roots.begin(), roots.end());
        }
        for (auto& [key, roots] : copied) state[key] = std::move(roots);
    };

    std::unordered_map<llvm::BasicBlock*, State> out;
    bool changed = true;
    while (changed)
    {
        changed = false;
        for (llvm::BasicBlock& block : *function)
        {
            State state;
            for (llvm::BasicBlock* predecessor : llvm::predecessors(&block))
                merge(state, out[predecessor]);
            for (auto it = block.begin(); it != block.end(); ++it)
            {
                transfer(*it, state);
            }
            State& previous = out[&block];
            if (previous != state) { previous = std::move(state); changed = true; }
        }
    }
    for (const auto& candidate : candidates->second)
    {
        if (candidate.Return == nullptr) continue;
        // The fields as the returned aggregate was LOADED: a view field's move-out cleanup nulls
        // the slot between that load and the `ret`, which would hide the root it carried.
        llvm::Instruction* stopAt = candidate.Return;
        llvm::Value* returnedStorage = candidate.Value.Storage;
        llvm::Value* returnedValue = candidate.Return->getReturnValue();
        // A hidden result slot return stores the loaded aggregate into the slot before `ret void`.
        if (returnedValue == nullptr)
            for (auto it = candidate.Return->getReverseIterator(); it != candidate.Return->getParent()->rend(); ++it)
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it);
                    store != nullptr && store->getValueOperand()->getType()->isAggregateType())
                {
                    if (auto* slot = llvm::dyn_cast<llvm::Argument>(store->getPointerOperand());
                        slot != nullptr && slot->hasStructRetAttr())
                        returnedValue = store->getValueOperand();
                    break;
                }
        if (auto* loaded = llvm::dyn_cast_or_null<llvm::LoadInst>(returnedValue))
        {
            stopAt = loaded;
            // `return move h;` carries no Storage: the loaded slot is the returned struct.
            if (returnedStorage == nullptr) returnedStorage = loaded->getPointerOperand();
        }
        if (returnedStorage == nullptr || !returnedStorage->getType()->isPointerTy()) continue;
        llvm::BasicBlock* stopBlock = stopAt->getParent();
        State state;
        for (llvm::BasicBlock* predecessor : llvm::predecessors(stopBlock))
            merge(state, out[predecessor]);
        for (llvm::Instruction& instruction : *stopBlock)
        {
            if (&instruction == stopAt) break;
            transfer(instruction, state);
        }
        std::string valueRoot;
        std::vector<int64_t> valueIndices;
        if (!slotPath(returnedStorage, valueRoot, valueIndices)) continue;
        const std::string prefix = makeKey(valueRoot, valueIndices);
        for (const auto& [key, reached] : state)
        {
            // The caller's result slot outlives this frame: `m.self = &m` of a native NRVO local.
            Roots roots = reached;
            roots.erase(resultSlotKey);
            if (!key.starts_with(prefix) || roots.empty()) continue;
            auto data = compiler->dataStructures.find(candidate.Value.TypeAndValue.TypeName);
            std::string fieldName;
            std::function<std::string(llvm::StructType*)> firstPointerField =
                [&](llvm::StructType* structure) -> std::string {
                    if (structure == nullptr) return {};
                    std::unordered_set<llvm::StructType*> seen;
                    std::function<std::string(llvm::StructType*)> visit =
                        [&](llvm::StructType* current) -> std::string {
                            if (current == nullptr || !seen.insert(current).second) return {};
                            auto nestedData = std::find_if(compiler->dataStructures.begin(),
                                compiler->dataStructures.end(), [&](const auto& entry) {
                                    return entry.second.StructType == current;
                                });
                            if (nestedData == compiler->dataStructures.end()) return {};
                            const auto& fields = nestedData->second.StructFields;
                            for (size_t fieldIndex = 0; fieldIndex < current->getNumElements(); ++fieldIndex)
                            {
                                llvm::Type* fieldType = current->getElementType(
                                    static_cast<unsigned>(fieldIndex));
                                while (auto* array = llvm::dyn_cast<llvm::ArrayType>(fieldType))
                                    fieldType = array->getElementType();
                                if (fieldIndex >= fields.size()) continue;
                                const std::string& component = fields[fieldIndex].VariableName;
                                if (fieldType->isPointerTy()) return component;
                                if (auto* nested = llvm::dyn_cast<llvm::StructType>(fieldType))
                                {
                                    std::string child = visit(nested);
                                    if (!child.empty()) return component + "." + child;
                                }
                            }
                            return {};
                        };
                    return visit(structure);
                };
            if (auto address = storeAddresses.find(key); address != storeAddresses.end()
                && data != compiler->dataStructures.end() && data->second.StructType != nullptr)
            {
                // FieldAddressRoot also names a store made through an alias (`hp = &o.h; hp.v = m;`).
                int64_t storeOffset = 0;
                int64_t valueOffset = 0;
                auto addressBase = [&](llvm::Value* address, int64_t& offset) -> const llvm::Value* {
                    if (auto* root = FieldAddressRoot(address, layout, offset)) return root;
                    // A native NRVO local: its fields are addressed off the result slot.
                    llvm::APInt at(layout.getIndexTypeSizeInBits(address->getType()), 0);
                    llvm::Value* base = address->stripAndAccumulateConstantOffsets(layout, at, true);
                    offset = at.getSExtValue();
                    if (IsStructRetArgument(base)) return base;
                    // `hp = &o.h; hp.v = m;`: every reaching value of hp is the same slot address.
                    auto* load = llvm::dyn_cast<llvm::LoadInst>(base);
                    auto* slot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
                    std::vector<llvm::Value*> reaching;
                    if (slot == nullptr || !IsAddressOnlyPointerSlot(slot)
                        || !ReachingPointerSlotStores(slot, load->getParent(), load, reaching) || reaching.empty())
                        return nullptr;
                    std::optional<int64_t> aliasAt;
                    for (llvm::Value* value : reaching)
                    {
                        llvm::APInt inner(layout.getIndexTypeSizeInBits(value->getType()), 0);
                        if (!IsStructRetArgument(value->stripAndAccumulateConstantOffsets(layout, inner, true))
                            || (aliasAt && *aliasAt != inner.getSExtValue()))
                            return nullptr;
                        aliasAt = inner.getSExtValue();
                    }
                    offset += *aliasAt;
                    return llvm::getUnderlyingObject(reaching.front());
                };
                const llvm::Value* storeBase = addressBase(address->second, storeOffset);
                const llvm::Value* valueBase = addressBase(returnedStorage, valueOffset);
                if (storeBase != nullptr && storeBase == valueBase)
                    fieldName = pointerFieldAt(data->second.StructType, storeOffset - valueOffset);
            }
            if (fieldName.empty() && key == prefix)
            {
                if (data == compiler->dataStructures.end() || data->second.StructType == nullptr) continue;
                fieldName = firstPointerField(data->second.StructType);
                if (fieldName.empty() && !data->second.StructFields.empty())
                    fieldName = data->second.StructFields.front().VariableName;
            }
            else if (fieldName.empty())
            {
                const std::string suffix = key.substr(prefix.size());
                std::vector<int64_t> indices;
                std::vector<int64_t> gepIndices;
                for (size_t start = 0, end = suffix.find('/'); end != std::string::npos;
                     start = end + 1, end = suffix.find('/', start))
                    gepIndices.push_back(std::strtoll(suffix.substr(start, end - start).c_str(), nullptr, 10));
                for (size_t start = 0; start < gepIndices.size();)
                {
                    size_t end = start;
                    while (end < gepIndices.size() && gepIndices[end] != GepBoundary) ++end;
                    if (end > start) indices.insert(indices.end(), gepIndices.begin() + start + 1,
                                                    gepIndices.begin() + end);
                    start = end + 1;
                }
                if (indices.empty()) continue;
                std::function<llvm::StructType*(llvm::Type*)> findStructDataType = [&](llvm::Type* type) {
                    if (auto* array = llvm::dyn_cast<llvm::ArrayType>(type))
                        return findStructDataType(array->getElementType());
                    return llvm::dyn_cast<llvm::StructType>(type);
                };
                if (data == compiler->dataStructures.end()) continue;
                auto* currentType = data->second.StructType;
                if (currentType == nullptr) continue;
                size_t indexPos = 0;
                bool valid = true;
                while (currentType != nullptr && indexPos < indices.size())
                {
                    int64_t fieldIndex = indices[indexPos++];
                    if ((fieldIndex < 0 || static_cast<uint64_t>(fieldIndex) >= currentType->getNumElements())
                        && data->second.StructFields.size() == 1
                        && llvm::isa<llvm::ArrayType>(currentType->getElementType(0)))
                    {
                        fieldIndex = 0;
                        indexPos = 1;
                    }
                    if (fieldIndex < 0 || static_cast<uint64_t>(fieldIndex) >= currentType->getNumElements())
                    { valid = false; break; }
                    std::string component = static_cast<size_t>(fieldIndex) < data->second.StructFields.size()
                        ? data->second.StructFields[fieldIndex].VariableName : "field";
                    if (!fieldName.empty()) fieldName += ".";
                    fieldName += component;
                    llvm::Type* fieldType = currentType->getElementType(static_cast<unsigned>(fieldIndex));
                    while (llvm::isa<llvm::ArrayType>(fieldType) && indexPos < indices.size())
                    {
                        fieldType = llvm::cast<llvm::ArrayType>(fieldType)->getElementType();
                        ++indexPos;
                    }
                    currentType = findStructDataType(fieldType);
                    if (currentType == nullptr) break;
                    data = std::find_if(compiler->dataStructures.begin(), compiler->dataStructures.end(),
                        [&](const auto& entry) { return entry.second.StructType == currentType; });
                    if (data == compiler->dataStructures.end()) { valid = false; break; }
                }
                if (valid && currentType != nullptr && indexPos == indices.size())
                {
                    std::string child = firstPointerField(currentType);
                    if (!child.empty()) fieldName += "." + child;
                }
                if (!valid || fieldName.empty()) continue;
            }
            LogErrorContext(candidate.Context, std::format(
                "cannot return '{}': its field '{}' holds the address of '{}', which points into "
                "this function's own frame and would dangle once the function returns",
                !candidate.Value.CallerName.get().empty() ? candidate.Value.CallerName.get()
                    : !candidate.Value.TypeAndValue.VariableName.empty() ? candidate.Value.TypeAndValue.VariableName
                    : SpellType(*compiler, candidate.Value.TypeAndValue),
                fieldName, rootNameFor(*roots.begin(), candidate.RootNames)));
        }
    }
    returnedStructFrameCandidates_.erase(candidates);
}

bool MainListener::BodyMayMeetExpectedError(antlr4::ParserRuleContext* body) const
{
        if (!compilerLLVM->expectedError.empty() || !compilerLLVM->fileScopeExpectationFrames_.empty()) return true;
        if (body->start == nullptr || body->stop == nullptr) return true;
        auto* source = dynamic_cast<SourceInputStream*>(body->start->getInputStream());
        return source == nullptr
            || source->Contains(body->start->getStartIndex(), body->stop->getStopIndex(), "expect_error");
}

MainListener::ExpectErrorRecoveryMark MainListener::MarkExpectErrorRecoveryState() const
{
        ExpectErrorRecoveryMark mark;
        mark.structScopeDepth = structScopeStack.size();
        mark.lambdaExpectedType = lambdaExpectedType;
        mark.lastLambdaType = lastLambdaType;
        mark.declExpectedType = declExpectedType;
        mark.pendingCxxCastInitContext = pendingCxxCastInitContext_;
        mark.lambdaDiscardRhs = lambdaDiscardRhs_;
        mark.lambdaLockThisReceiver = lambdaLockThisReceiver;
        mark.lambdaLockThisMode = lambdaLockThisMode;
        mark.currentLockSet = currentLockSet;
        mark.lambdaReturnInferredFn = lambdaReturnInferredFn_;
        mark.lambdaReturnInferredName = lambdaReturnInferredName_;
        mark.borrowSinkMark = compilerLLVM->borrowSinkCount_;
        mark.straightLineReturned = straightLineReturned_;
        mark.currentFunctionIsVariadic = currentFunctionIsVariadic;
        mark.addressOfOperandDepth = addressOfOperandDepth_;
        mark.arrowOwnedTempsSize = arrowOwnedTemps_.size();
        mark.lastParenExprType = lastParenExprType;
        mark.lastParenExprStorage = lastParenExprStorage;
        mark.lastParenExprFromOwningTempField = lastParenExprFromOwningTempField;
        mark.lastParenExprOwningTempParent = lastParenExprOwningTempParent;
        mark.lastParenExprOwningStructName = lastParenExprOwningStructName;
        mark.lastParenExprFieldName = lastParenExprFieldName;
        mark.lastParenExprCallerName = lastParenExprCallerName;
        mark.lastParenExprNamed = lastParenExprNamed;
        mark.lastRedundantAsCtx = lastRedundantAsCtx_;
        mark.lastRedundantAsNamed = lastRedundantAsNamed_;
        mark.pendingCxxSretDest = compilerLLVM->pendingCxxSretDest_;
        mark.pendingCxxSretTargetDest = compilerLLVM->pendingCxxSretTargetDest_;
        mark.pendingCxxSretCallSite = compilerLLVM->pendingCxxSretCallSite_;
        mark.pendingCxxSretTypeName = compilerLLVM->pendingCxxSretTypeName_;
        mark.pendingCxxSretForFixedArray = compilerLLVM->pendingCxxSretForFixedArray_;
        mark.pendingCxxSretReturn = compilerLLVM->pendingCxxSretReturn_;
        mark.pendingCxxTernaryDeclDest = compilerLLVM->pendingCxxTernaryDeclDest_;
        mark.pendingCxxTernaryDeclTypeName = compilerLLVM->pendingCxxTernaryDeclTypeName_;
        mark.pendingCxxTernaryDeclConsumed = compilerLLVM->pendingCxxTernaryDeclConsumed_;
        mark.pendingCxxTernaryDeclFailed = compilerLLVM->pendingCxxTernaryDeclFailed_;
        mark.pendingCxxTernaryDeclArmType = compilerLLVM->pendingCxxTernaryDeclArmType_;
        mark.pendingCxxTernaryDeclArmCat = compilerLLVM->pendingCxxTernaryDeclArmCat_;
        mark.lastCxxRetTemp = compilerLLVM->lastCxxRetTemp_;
        mark.lastCxxRetValue = compilerLLVM->lastCxxRetValue_;
        mark.lastLoweredRetTemp = compilerLLVM->lastLoweredRetTemp_;
        mark.lastLoweredRetValue = compilerLLVM->lastLoweredRetValue_;
        mark.lastLoweredCopyRetTemp = compilerLLVM->lastLoweredInPlaceRetTemp_;
        if (compilerLLVM->module != nullptr)
            for (auto& function : *compilerLLVM->module)
            {
                if (function.isDeclaration()) continue;
                for (auto& block : function)
                    if (cflat_llvm::GetTerminatorOrNull(&block) == nullptr)
                    {
                        mark.openFunctions.insert(&function);
                        break;
                    }
            }
        return mark;
}

void MainListener::RestoreExpectErrorRecoveryState(const ExpectErrorRecoveryMark& mark,
                                                    llvm::Function* resumedFunction)
{
        if (structScopeStack.size() > mark.structScopeDepth) structScopeStack.resize(mark.structScopeDepth);
        lambdaExpectedType = mark.lambdaExpectedType;
        lastLambdaType = mark.lastLambdaType;
        declExpectedType = mark.declExpectedType;
        pendingCxxCastInitContext_ = mark.pendingCxxCastInitContext;
        lambdaDiscardRhs_ = mark.lambdaDiscardRhs;
        lambdaLockThisReceiver = mark.lambdaLockThisReceiver;
        lambdaLockThisMode = mark.lambdaLockThisMode;
        currentLockSet = mark.currentLockSet;
        lambdaReturnInferredFn_ = mark.lambdaReturnInferredFn;
        lambdaReturnInferredName_ = mark.lambdaReturnInferredName;
        // Every abandoned body is restored through here: a sink it recorded must not report later.
        compilerLLVM->DropBorrowSinksSince(mark.borrowSinkMark);
        straightLineReturned_ = mark.straightLineReturned;
        currentFunctionIsVariadic = mark.currentFunctionIsVariadic;
        addressOfOperandDepth_ = mark.addressOfOperandDepth;
        if (arrowOwnedTemps_.size() > mark.arrowOwnedTempsSize)
            arrowOwnedTemps_.resize(mark.arrowOwnedTempsSize);
        lastParenExprType = mark.lastParenExprType;
        lastParenExprStorage = mark.lastParenExprStorage;
        lastParenExprFromOwningTempField = mark.lastParenExprFromOwningTempField;
        lastParenExprOwningTempParent = mark.lastParenExprOwningTempParent;
        lastParenExprOwningStructName = mark.lastParenExprOwningStructName;
        lastParenExprFieldName = mark.lastParenExprFieldName;
        lastParenExprCallerName = mark.lastParenExprCallerName;
        lastParenExprNamed = mark.lastParenExprNamed;
        lastRedundantAsCtx_ = mark.lastRedundantAsCtx;
        lastRedundantAsNamed_ = mark.lastRedundantAsNamed;
        compilerLLVM->pendingCxxSretDest_ = mark.pendingCxxSretDest;
        compilerLLVM->pendingCxxSretTargetDest_ = mark.pendingCxxSretTargetDest;
        compilerLLVM->pendingCxxSretCallSite_ = mark.pendingCxxSretCallSite;
        compilerLLVM->pendingCxxSretTypeName_ = mark.pendingCxxSretTypeName;
        compilerLLVM->pendingCxxSretForFixedArray_ = mark.pendingCxxSretForFixedArray;
        compilerLLVM->pendingCxxSretReturn_ = mark.pendingCxxSretReturn;
        compilerLLVM->pendingCxxTernaryDeclDest_ = mark.pendingCxxTernaryDeclDest;
        compilerLLVM->pendingCxxTernaryDeclTypeName_ = mark.pendingCxxTernaryDeclTypeName;
        compilerLLVM->pendingCxxTernaryDeclConsumed_ = mark.pendingCxxTernaryDeclConsumed;
        compilerLLVM->pendingCxxTernaryDeclFailed_ = mark.pendingCxxTernaryDeclFailed;
        compilerLLVM->pendingCxxTernaryDeclArmType_ = mark.pendingCxxTernaryDeclArmType;
        compilerLLVM->pendingCxxTernaryDeclArmCat_ = mark.pendingCxxTernaryDeclArmCat;
        compilerLLVM->lastCxxRetTemp_ = mark.lastCxxRetTemp;
        compilerLLVM->lastCxxRetValue_ = mark.lastCxxRetValue;
        compilerLLVM->lastLoweredRetTemp_ = mark.lastLoweredRetTemp;
        compilerLLVM->lastLoweredRetValue_ = mark.lastLoweredRetValue;
        compilerLLVM->lastLoweredInPlaceRetTemp_ = mark.lastLoweredCopyRetTemp;

        if (compilerLLVM->module != nullptr)
            for (auto& function : *compilerLLVM->module)
            {
                if (&function == resumedFunction || function.isDeclaration()
                    || mark.openFunctions.count(&function) != 0)
                    continue;
                bool incomplete = false;
                for (auto& block : function)
                    if (cflat_llvm::GetTerminatorOrNull(&block) == nullptr)
                    {
                        incomplete = true;
                        break;
                    }
                if (!incomplete) continue;
                compilerLLVM->SealAbandonedFunction(&function);
                compilerLLVM->DiscardAbandonedFunction(&function);
            }
}

namespace {

// A discarded `if const` arm is never code-generated, so its jumps are checked here. Loops bind
// continue and break, switches bind break, and a lambda body is a boundary (both flags false).
void CheckDiscardedArmJumps(LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    bool continueTarget, bool breakTarget)
{
    if (node == nullptr) return;
    if (auto* jump = RuleAs<CFlatParser::JumpStatementContext>(node))
    {
        if (jump->Continue() && !continueTarget)
            MainListener::LogErrorContext(compiler, jump, "'continue' statement not in loop statement");
        else if (jump->Break() && !breakTarget)
            MainListener::LogErrorContext(compiler, jump, "'break' statement not in loop or switch statement");
        return;
    }
    if (RuleAs<CFlatParser::LambdaExpressionContext>(node))
    {
        continueTarget = false;
        breakTarget = false;
    }
    else if (RuleAs<CFlatParser::IterationStatementContext>(node))
    {
        continueTarget = true;
        breakTarget = true;
    }
    else if (auto* selection = RuleAs<CFlatParser::SelectionStatementContext>(node);
        selection != nullptr && selection->Switch())
    {
        breakTarget = true;
    }
    if (auto* rule = TreeAs<antlr4::ParserRuleContext>(node))
    {
        for (auto* child : rule->children)
            CheckDiscardedArmJumps(compiler, child, continueTarget, breakTarget);
    }
}

using LoopConstKind = std::function<int(const LLVMBackend::NamedVariable&)>;

bool IsImplicitMoveReturnLocal(LLVMBackend* compiler,
                               CFlatParser::AssignmentExpressionContext* expression,
                               const LLVMBackend::NamedVariable& source,
                               const std::string& targetType,
                               bool explicitMove)
{
        if (explicitMove || expression == nullptr || source.TypeAndValue.Pointer
            || source.TypeAndValue.IsAlias
            || !compiler->IsCxxRecord(compiler->ResolveTypeAlias(source.TypeAndValue.TypeName))
            || !compiler->IsCxxRecord(compiler->ResolveTypeAlias(targetType)))
            return false;

        // The parse shape proves a bare identifier (with only parentheses around it). Match its
        // already-resolved storage to the local/parameter lookup; fields, globals and aliases differ.
        auto* identifier = BareIdentifierInExpression(UnwrapInitializerParens(expression));
        if (identifier == nullptr) return false;
        const auto local = compiler->GetScopedLocalOrArgument(identifier->getText());
        const bool sameResolvedValue = local.Storage != nullptr
            ? local.Storage == source.Storage
            : local.Primary != nullptr && local.Primary == source.Primary;
        return sameResolvedValue && !local.IsStaticLocal && !local.TypeAndValue.IsAlias
            && !local.IsAliasBorrow && !local.IsAliasReturnBorrow && !local.IsBorrowed
            && !local.IsBorrowedOwningValue && !local.IsRangeForBorrow
            && !local.IsClosureRefCapture && !local.IsClosureValueCapture;
}

LLVMBackend::CxxConvertingCtorResult ConvertThroughCxxReturnCtor(
    LLVMBackend* compiler, LLVMBackend::NamedVariable& converted,
    const LLVMBackend::NamedVariable& source,
    CFlatParser::AssignmentExpressionContext* expression,
    const std::string& targetType, llvm::Value* intoSlot, std::string& refusal,
    bool explicitMove)
{
        if (IsImplicitMoveReturnLocal(compiler, expression, source, targetType, explicitMove))
        {
            converted = source;
            converted.IsRvalue = true;
            // A return xvalue is still backed by the named local's storage. Clearing the caller
            // spelling makes the constructor wrapper preserve the explicit value category above.
            converted.CallerName.clear();
            const auto verdict = compiler->ConvertThroughCxxConvertingCtor(
                converted, targetType, intoSlot, refusal);
            if (verdict == LLVMBackend::CxxConvertingCtorResult::Converted)
                return verdict;
            // A deleted rvalue constructor is clang's refusal: the const& fallback must not mask it.
            if (verdict == LLVMBackend::CxxConvertingCtorResult::Refused
                && compiler->HasDeletedConvertingCtor(targetType))
                return verdict;
        }

        converted = source;
        return compiler->ConvertThroughCxxConvertingCtor(converted, targetType, intoSlot, refusal);
}

// A loop body is emitted once, before its back-edge exists; collect const-pointee stores first
// so receiver lookup joins the back-edge state at the loop header.

std::string LoopSimplePostfixName(CFlatParser::PostfixExpressionContext* postfix,
                                  bool& isCall)
{
        isCall = false;
        if (postfix == nullptr || postfix->primaryExpression() == nullptr) return {};
        auto* primary = postfix->primaryExpression();
        auto* identifier = primary->genericIdentifier();
        if (identifier == nullptr || identifier->genericTypeParameters() != nullptr
            || identifier->Identifier() == nullptr)
            return {};

        std::string name = identifier->Identifier()->getText();
        bool wantMember = false;
        bool sawCall = false;
        for (size_t i = 1; i < postfix->children.size(); ++i)
        {
            auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
            if (terminal != nullptr)
            {
                const std::string token = terminal->getText();
                if (token == "." || token == "->")
                {
                    if (wantMember || sawCall) return {};
                    wantMember = true;
                }
                else if (token == "(")
                {
                    if (wantMember || sawCall) return {};
                    sawCall = true;
                }
                else if (token != ")")
                    return {};
                continue;
            }
            if (auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i]))
            {
                if (!wantMember) return {};
                name += "." + member->getText();
                wantMember = false;
                continue;
            }
            if (RuleAs<CFlatParser::ArgumentExpressionListContext>(postfix->children[i]) != nullptr
                && sawCall)
                continue;
            return {};
        }
        if (wantMember) return {};
        isCall = sawCall;
        return name;
}

antlr4::ParserRuleContext* LoopOnlyRuleChild(antlr4::ParserRuleContext* parent)
{
        if (parent == nullptr) return nullptr;
        antlr4::ParserRuleContext* only = nullptr;
        for (antlr4::tree::ParseTree* child : parent->children)
            if (auto* rule = TreeAs<antlr4::ParserRuleContext>(child))
            {
                if (only != nullptr) return nullptr;
                only = rule;
            }
        return only;
}

CFlatParser::UnaryExpressionContext* LoopUnwrapUnary(antlr4::ParserRuleContext* node)
{
        while (node != nullptr)
        {
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node)) return unary;
            node = LoopOnlyRuleChild(node);
        }
        return nullptr;
}

LLVMBackend::NamedVariable LoopLookupLoopValue(LLVMBackend* compiler, const std::string& name)
{
        if (compiler == nullptr || name.empty()) return {};
        auto value = compiler->GetScopedLocalOrArgument(name);
        if (value.Storage != nullptr) return value;
        const LLVMBackend::StructData* owner = nullptr;
        int fieldIndex = -1;
        if (const auto* thisValue = compiler->FindImplicitThisField(name, &owner, &fieldIndex);
            thisValue != nullptr && owner != nullptr && fieldIndex >= 0
            && static_cast<size_t>(fieldIndex) < owner->StructFields.size())
        {
            value.Storage = thisValue->Storage;
            value.TypeAndValue = owner->StructFields[static_cast<size_t>(fieldIndex)];
            if (!name.empty() || value.TypeAndValue.Rare.engaged())
                value.TypeAndValue.Rare.mut().ParentVariableName = name;
            return value;
        }
        if (const std::string shared = FindSharedStaticAt(compiler, nullptr, name); !shared.empty())
            return compiler->GetGlobalVariableNV(shared);
        value = compiler->GetGlobalVariableNV(name);
        if (value.Storage == nullptr)
            value = compiler->GetGlobalVariableNV(compiler->ResolveQualifiedName(name));
        return value;
}

LLVMBackend::TypeAndValue LoopFunctionReturn(LLVMBackend* compiler, const std::string& name)
{
        if (compiler == nullptr || name.empty()) return {};
        if (LoopLookupLoopValue(compiler, name).Storage != nullptr) return {};
        auto type = compiler->GetFunctionReturnTypeInfo(name);
        if (type.TypeName.empty())
            type = compiler->GetFunctionReturnTypeInfo(compiler->ResolveQualifiedName(name));
        return type;
}

bool LoopValueMayPointToConstCxxObject(CFlatParser::AssignmentExpressionContext* expression,
                                       LLVMBackend* compiler, const LoopConstKind& constKind);
bool LoopUnaryValueMayPointToConstCxxObject(CFlatParser::UnaryExpressionContext* unary,
                                            LLVMBackend* compiler, const LoopConstKind& constKind);

bool LoopConstObjectAddress(CFlatParser::CastExpressionContext* expression,
                            LLVMBackend* compiler, const LoopConstKind& constKind)
{
        auto* operand = LoopUnwrapUnary(expression);
        if (operand == nullptr) return false;
        if (operand->unaryOperator() != nullptr)
        {
            if (operand->unaryOperator()->getText() == "*")
                return LoopUnaryValueMayPointToConstCxxObject(
                    LoopUnwrapUnary(operand->castExpression()), compiler, constKind);
            return false;
        }
        auto* postfix = operand->postfixExpression();
        if (postfix == nullptr) return false;
        if (auto* primary = postfix->primaryExpression(); primary != nullptr
            && primary->LeftParen() != nullptr && primary->expression() != nullptr)
            return LoopValueMayPointToConstCxxObject(primary->expression()->assignmentExpression(), compiler, constKind);

        bool isCall = false;
        const std::string name = LoopSimplePostfixName(postfix, isCall);
        if (name.empty()) return false;
        if (isCall)
        {
            const auto result = LoopFunctionReturn(compiler, name);
            return result.CxxConstRef() || (result.Pointer && result.PointeeConstBit());
        }
        auto source = LoopLookupLoopValue(compiler, name);
        return source.Storage != nullptr && constKind(source) != 0;
}

bool LoopUnaryValueMayPointToConstCxxObject(CFlatParser::UnaryExpressionContext* unary,
                                            LLVMBackend* compiler, const LoopConstKind& constKind)
{
        if (unary == nullptr) return false;
        if (unary->unaryOperator() != nullptr)
        {
            const std::string op = unary->unaryOperator()->getText();
            if (op == "&") return LoopConstObjectAddress(unary->castExpression(), compiler, constKind);
            if (op == "*")
                return LoopUnaryValueMayPointToConstCxxObject(
                    LoopUnwrapUnary(unary->castExpression()), compiler, constKind);
            return false;
        }
        auto* postfix = unary->postfixExpression();
        if (postfix == nullptr) return false;
        if (auto* primary = postfix->primaryExpression(); primary != nullptr
            && primary->LeftParen() != nullptr && primary->expression() != nullptr)
            return LoopValueMayPointToConstCxxObject(primary->expression()->assignmentExpression(), compiler, constKind);

        bool isCall = false;
        const std::string name = LoopSimplePostfixName(postfix, isCall);
        if (name.empty()) return false;
        if (isCall)
        {
            const auto result = LoopFunctionReturn(compiler, name);
            return result.Pointer && result.PointeeConstBit();
        }
        auto source = LoopLookupLoopValue(compiler, name);
        return source.Storage != nullptr && source.TypeAndValue.Pointer
            && constKind(source) != 0;
}

bool LoopConditionalValueMayPointToConstCxxObject(CFlatParser::ConditionalExpressionContext* expression,
                                                  LLVMBackend* compiler, const LoopConstKind& constKind)
{
        if (expression == nullptr) return false;
        if (expression->expression() != nullptr && expression->conditionalExpression() != nullptr)
            return LoopValueMayPointToConstCxxObject(expression->expression()->assignmentExpression(), compiler, constKind)
                || LoopConditionalValueMayPointToConstCxxObject(expression->conditionalExpression(), compiler, constKind);
        auto* unary = LoopUnwrapUnary(expression);
        return LoopUnaryValueMayPointToConstCxxObject(unary, compiler, constKind);
}

bool LoopValueMayPointToConstCxxObject(CFlatParser::AssignmentExpressionContext* expression,
                                       LLVMBackend* compiler, const LoopConstKind& constKind)
{
        if (expression == nullptr) return false;
        if (HasAssignmentOperator(expression))
            return LoopValueMayPointToConstCxxObject(expression->assignmentExpression(), compiler, constKind);
        return LoopConditionalValueMayPointToConstCxxObject(expression->conditionalExpression(), compiler, constKind);
}

std::string LoopSimpleAssignmentTarget(CFlatParser::UnaryExpressionContext* unary)
{
        if (unary == nullptr || unary->unaryOperator() != nullptr || unary->postfixExpression() == nullptr)
            return {};
        auto* postfix = unary->postfixExpression();
        bool isCall = false;
        if (postfix->children.size() != 1) return {};
        std::string name = LoopSimplePostfixName(postfix, isCall);
        if (isCall || name.empty()) return {};
        return name;
}

// A plain name or a member path (`v`, `h.v`, `h->v`) as an assignment target; no index, no call.
// LoopSimpleAssignmentTarget takes only the bare name, so the field targets need this wider form.
std::string LoopAssignedPathTarget(CFlatParser::UnaryExpressionContext* unary)
{
        if (unary == nullptr || unary->unaryOperator() != nullptr || unary->postfixExpression() == nullptr)
            return {};
        bool isCall = false;
        const std::string path = LoopSimplePostfixName(unary->postfixExpression(), isCall);
        return isCall ? std::string() : path;
}

std::string LoopDeclaredName(CFlatParser::DeclaratorContext* declarator)
{
        if (declarator == nullptr || declarator->directDeclarator() == nullptr) return {};
        auto* direct = declarator->directDeclarator();
        while (direct != nullptr)
        {
            if (direct->Identifier() != nullptr) return direct->Identifier()->getText();
            declarator = direct->declarator();
            direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
        }
        return {};
}

bool IsFirstIterationBreakCondition(LLVMBackend* compiler,
                                    CFlatParser::SelectionStatementContext* selection)
{
        if (selection == nullptr || selection->expression() == nullptr) return false;
        auto* condition = selection->expression();
        std::string conditionText = condition->getText();
        for (antlr4::tree::ParseTree* ancestor = selection->parent; ancestor != nullptr;
             ancestor = ancestor->parent)
        {
            if (auto* nestedSelection = RuleAs<CFlatParser::SelectionStatementContext>(ancestor);
                nestedSelection != nullptr && nestedSelection->Switch() != nullptr)
                return false;
            auto* loop = RuleAs<CFlatParser::IterationStatementContext>(ancestor);
            if (loop == nullptr) continue;
            auto* forCondition = loop->forCondition();
            if (forCondition == nullptr || forCondition->forDeclaration() == nullptr
                || forCondition->forDeclaration()->initDeclaratorList() == nullptr)
                return false;
            for (auto* item : forCondition->forDeclaration()->initDeclaratorList()->initDeclarator())
            {
                const auto initial = item->initializer() != nullptr
                    ? FoldCompileTimeInt(compiler, item->initializer()->assignmentExpression())
                    : std::nullopt;
                const std::string name = LoopDeclaredName(item->declarator());
                if (name.empty() || !initial.has_value()) continue;
                const std::string value = std::to_string(*initial);
                if (conditionText == name + "==" + value || conditionText == value + "==" + name)
                {
                    const size_t conditionToken = selection->expression()->getStart()->getTokenIndex();
                    bool priorUse = false;
                    auto scan = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
                        if (node == nullptr || priorUse) return;
                        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
                        {
                            auto* token = terminal->getSymbol();
                            if (token->getText() == name && token->getTokenIndex() < conditionToken)
                                priorUse = true;
                            return;
                        }
                        for (auto* child : node->children) self(self, child);
                    };
                    scan(scan, loop->statement());
                    if (!priorUse) return true;
                }
            }
            return false;
        }
        return false;
}

bool LoopDeclarationHasName(CFlatParser::DeclarationContext* declaration, const std::string& name)
{
        if (declaration == nullptr || declaration->initDeclaratorList() == nullptr) return false;
        for (auto* item : declaration->initDeclaratorList()->initDeclarator())
            if (LoopDeclaredName(item->declarator()) == name) return true;
        return false;
}

bool LoopBlockItemDeclaresName(CFlatParser::BlockItemContext* item, const std::string& name)
{
        if (item == nullptr) return false;
        if (LoopDeclarationHasName(item->declaration(), name)) return true;
        if (auto* destructuring = item->destructuringDeclaration(); destructuring != nullptr)
            for (auto* entry : destructuring->destructuringEntry())
                if (entry->Identifier() != nullptr && entry->Identifier()->getText() == name)
                    return true;
        return false;
}

bool LoopAssignmentIsShadowed(antlr4::ParserRuleContext* assignment,
                              CFlatParser::IterationStatementContext* loop,
                              const std::string& name)
{
        for (antlr4::tree::ParseTree* ancestor = assignment != nullptr ? assignment->parent : nullptr;
             ancestor != nullptr && ancestor != loop; ancestor = ancestor->parent)
        {
            if (auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ancestor))
            {
                auto* list = compound->blockItemList();
                if (list == nullptr) continue;
                auto items = list->blockItem();
                size_t current = items.size();
                for (size_t i = 0; i < items.size(); ++i)
                {
                    for (antlr4::tree::ParseTree* node = assignment; node != nullptr && node != compound;
                         node = node->parent)
                        if (node == items[i])
                        {
                            current = i;
                            break;
                        }
                    if (current != items.size()) break;
                }
                for (size_t i = 0; i < current; ++i)
                    if (LoopBlockItemDeclaresName(items[i], name)) return true;
            }
            if (auto* nestedLoop = RuleAs<CFlatParser::IterationStatementContext>(ancestor))
            {
                if (nestedLoop->declarationSpecifiers() != nullptr && nestedLoop->In()
                    && nestedLoop->Identifier() != nullptr && nestedLoop->Identifier()->getText() == name)
                    return true;
                if (auto* condition = nestedLoop->forCondition(); condition != nullptr
                    && condition->forDeclaration() != nullptr
                    && condition->forDeclaration()->initDeclaratorList() != nullptr)
                    for (auto* item : condition->forDeclaration()->initDeclaratorList()->initDeclarator())
                        if (LoopDeclaredName(item->declarator()) == name) return true;
            }
        }
        return false;
}

std::unordered_set<std::string> FindLoopBackEdgeCxxConstPointerTargets(
        LLVMBackend* compiler, CFlatParser::IterationStatementContext* loop,
        const LoopConstKind& constKind)
{
        if (compiler == nullptr || loop == nullptr) return {};
        std::unordered_set<std::string> targets;
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr)
                return;
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                assignment != nullptr && assignment->assignmentOperator() != nullptr
                && assignment->assignmentOperator()->getText() == "="
                && LoopValueMayPointToConstCxxObject(assignment->assignmentExpression(), compiler, constKind))
            {
                const std::string name = LoopSimpleAssignmentTarget(assignment->unaryExpression());
                const bool rangeVariable = loop->declarationSpecifiers() != nullptr && loop->In()
                    && loop->Identifier() != nullptr && loop->Identifier()->getText() == name;
                if (!name.empty() && !rangeVariable
                    && !LoopAssignmentIsShadowed(assignment, loop, name))
                    targets.insert(name);
            }
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visit(visit, loop);
        return targets;
}

// Bare `new` at the top of an assignment right side (same walk as MainListener::AsDirectNew).
CFlatParser::NewExpressionContext* LoopDirectNew(antlr4::tree::ParseTree* node)
{
        while (node != nullptr)
        {
            if (auto* ne = RuleAs<CFlatParser::NewExpressionContext>(node)) return ne;
            if (node->children.size() != 1) return nullptr;
            node = node->children[0];
        }
        return nullptr;
}

// Bare `nullptr` at the top of an assignment right side, through parentheses and nothing else.
bool LoopDirectNull(antlr4::tree::ParseTree* node)
{
        while (node != nullptr)
        {
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            {
                if (primary->NullPtrConstant() != nullptr) return true;
                node = primary->expression();
                continue;
            }
            if (node->children.size() != 1) return false;
            node = node->children[0];
        }
        return false;
}

// A name through parentheses and single-child rules; empty for anything else.
std::string LoopParenthesizedName(antlr4::tree::ParseTree* node)
{
        while (node != nullptr)
        {
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
            {
                if (auto* identifier = primary->genericIdentifier())
                    return identifier->genericTypeParameters() == nullptr && identifier->Identifier() != nullptr
                        ? identifier->Identifier()->getText() : std::string();
                node = primary->expression();
                continue;
            }
            if (node->children.size() != 1) return {};
            node = node->children[0];
        }
        return {};
}

// True when a statement or expression between node and loop may skip node on some iteration.
bool LoopStoreIsConditional(antlr4::tree::ParseTree* node, CFlatParser::IterationStatementContext* loop)
{
        for (antlr4::tree::ParseTree* child = node, *up = node->parent; up != nullptr && up != loop;
             child = up, up = up->parent)
        {
            if (RuleAs<CFlatParser::SelectionStatementContext>(up) != nullptr
                || RuleAs<CFlatParser::IterationStatementContext>(up) != nullptr)
                return true;
            const bool shortCircuit = RuleAs<CFlatParser::ConditionalExpressionContext>(up) != nullptr
                || RuleAs<CFlatParser::LogicalAndExpressionContext>(up) != nullptr
                || RuleAs<CFlatParser::LogicalOrExpressionContext>(up) != nullptr;
            if (shortCircuit && up->children.size() > 1 && child != up->children[0]) return true;
        }
        return false;
}

// Names a loop may rebind to a value that is not a bare `new`; borrowRebinds drops those whose only
// such stores are a bare `nullptr`, and adds `(v) = x`, any `&v`, `v++` / `v--` and a `new` on one path only.
// A lambda body only writes its own params / value captures. The view set does not track `&v` (a separate p2).
std::unordered_set<std::string> FindLoopViewRebindTargets(CFlatParser::IterationStatementContext* loop,
                                                          std::unordered_set<std::string>& borrowRebinds)
{
        std::unordered_set<std::string> targets;
        if (loop == nullptr) return targets;
        const auto noteBorrowRebind = [&](antlr4::ParserRuleContext* site, const std::string& name) {
            if (!name.empty() && !LoopAssignmentIsShadowed(site, loop, name)) borrowRebinds.insert(name);
        };
        auto visitAssignments = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr) return;
            if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
                assignment != nullptr && assignment->assignmentOperator() != nullptr)
            {
                const std::string name = LoopSimpleAssignmentTarget(assignment->unaryExpression());
                const bool rangeVariable = loop->declarationSpecifiers() != nullptr && loop->In()
                    && loop->Identifier() != nullptr && loop->Identifier()->getText() == name;
                if (!name.empty() && !rangeVariable && LoopDirectNew(assignment->assignmentExpression()) == nullptr
                    && !LoopAssignmentIsShadowed(assignment, loop, name))
                {
                    targets.insert(name);
                    if (!LoopDirectNull(assignment->assignmentExpression())) borrowRebinds.insert(name);
                }
                if (name.empty() && LoopDirectNew(assignment->assignmentExpression()) == nullptr
                    && !LoopDirectNull(assignment->assignmentExpression()))
                    noteBorrowRebind(assignment, LoopParenthesizedName(assignment->unaryExpression()));
                if (LoopDirectNew(assignment->assignmentExpression()) != nullptr
                    && LoopStoreIsConditional(assignment, loop))
                    noteBorrowRebind(assignment,
                        name.empty() ? LoopParenthesizedName(assignment->unaryExpression()) : name);
            }
            if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                unary != nullptr && unary->unaryOperator() != nullptr && unary->unaryOperator()->getText() == "&")
                noteBorrowRebind(unary, LoopParenthesizedName(unary->castExpression()));
            if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
                postfix != nullptr && postfix->children.size() == 2
                && (postfix->children[1]->getText() == "++" || postfix->children[1]->getText() == "--"))
                noteBorrowRebind(postfix, LoopParenthesizedName(postfix->primaryExpression()));
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visitAssignments(visitAssignments, loop);
        return targets;
}

} // namespace

// Records the loop's view-rebind targets (parse-tree walk) on the innermost loop frame.
static void NoteLoopBodyViewAssignments(LLVMBackend* compiler, CFlatParser::IterationStatementContext* loop)
{
    std::unordered_set<std::string> borrowRebinds;
    const auto targets = FindLoopViewRebindTargets(loop, borrowRebinds);
    compiler->NoteLoopViewAssignments(targets, borrowRebinds);
}

// A field view target (`h.v`, also `h->v`): its count lives in the field length slot, keyed by the
// root variable and the path text the codegen assigns. Kept out of the recursive walk's frame.
LLVM_ATTRIBUTE_NOINLINE static void InvalidateLoopFieldViewLength(LLVMBackend* compiler,
        const std::string& path, size_t dot)
{
        LLVMBackend::NamedVariable field;
        field.TypeAndValue.IsArrayView = true;
        field.FieldPathRoot = path.substr(0, dot);
        field.FieldPathText = path;
        compiler->SetArrayViewFieldLengthKnown(field, false);
}

static void InvalidateLoopViewsBoundToRawCasts(
        LLVMBackend* compiler, CFlatParser::IterationStatementContext* loop)
{
    if (compiler == nullptr || loop == nullptr) return;
    auto isArrayViewCast = [](CFlatParser::AssignmentExpressionContext* expression) {
        bool found = false;
        auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
            if (node == nullptr || found) return;
            if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
                cast != nullptr && cast->castTypeName() != nullptr
                && cast->castTypeName()->abstractDeclarator() != nullptr)
            {
                auto* abstract = cast->castTypeName()->abstractDeclarator();
                auto* suffix = abstract->arrayTypeSuffix();
                if (suffix != nullptr && suffix->arrayPtrSuffix() == nullptr
                    && suffix->arrayDimSpec() != nullptr
                    && std::ranges::all_of(suffix->arrayDimSpec()->assignmentExpression(),
                        [](auto* dimension) { return dimension == nullptr; }))
                    found = true;
            }
            for (antlr4::tree::ParseTree* child : node->children) self(self, child);
        };
        visit(visit, expression);
        return found;
    };
    auto visit = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr || RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr)
            return;
        if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
            assignment != nullptr && assignment->assignmentOperator() != nullptr
            && assignment->assignmentOperator()->getStart()->getType() == CFlatParser::Assign)
        {
            const std::string name = LoopAssignedPathTarget(assignment->unaryExpression());
            if (!name.empty() && isArrayViewCast(assignment->assignmentExpression()))
            {
                const size_t dot = name.find('.');
                if (dot == std::string::npos)
                {
                    auto target = compiler->GetScopedLocalOrArgument(name);
                    if (target.TypeAndValue.IsArrayView)
                        compiler->SetRawArrayLengthState(name, false, false, {});
                }
                else
                    InvalidateLoopFieldViewLength(compiler, name, dot);
            }
        }
        for (antlr4::tree::ParseTree* child : node->children) self(self, child);
    };
    visit(visit, loop);
}

void MainListener::MarkLoopBackEdgeCxxConstPointers(
        LLVMBackend* compiler, CFlatParser::IterationStatementContext* loop)
{
        if (compiler == nullptr || loop == nullptr) return;
        LoopConstKind constKind = [compiler](const LLVMBackend::NamedVariable& receiver) {
            return compiler->CxxConstReceiverKind(receiver);
        };
        // Rescan until no new name is marked: an alias made const later in the same body
        // (`q = &c; p = q;`) only shows as const once q is marked. Bounded by the chain length.
        for (bool marked = true; marked;)
        {
            marked = false;
            for (const std::string& name :
                 FindLoopBackEdgeCxxConstPointerTargets(compiler, loop, constKind))
                if (auto* variable = compiler->FindLiveNamedVariable(name);
                    variable != nullptr && variable->TypeAndValue.Pointer
                    && !variable->TypeAndValue.IsFunctionPointer
                    && !variable->TypeAndValue.PointeeConstBit()
                    && compiler->IsCxxRecord(variable->TypeAndValue.TypeName))
                {
                    variable->TypeAndValue.SetPointeeConstBit(true);
                    marked = true;
                }
        }
}

MainListener::RangeForContext* MainListener::FindActiveRangeForVariable(
        const LLVMBackend::NamedVariable& nv) {
        if (!nv.FieldName.empty()) return nullptr;
        std::string name = nv.CallerName.get().empty() ? nv.TypeAndValue.VariableName : nv.CallerName.get();
        for (auto it = rangeForStack_.rbegin(); it != rangeForStack_.rend(); ++it)
            if (it->variableName == name)
                return it->localElement ? nullptr : &*it;
        return nullptr;
    }

bool MainListener::IsActiveRangeCollectionElement(
        const LLVMBackend::NamedVariable& nv) const {
        if (!nv.IsElementAccess || nv.Storage == nullptr) return false;
        auto contains = [](llvm::Value* value, llvm::Value* base) {
            for (int depth = 0; value != nullptr && depth < 64; ++depth)
            {
                if (value == base) return true;
                auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
                if (gep == nullptr) return false;
                value = gep->getPointerOperand();
            }
            return false;
        };
        for (auto it = rangeForStack_.rbegin(); it != rangeForStack_.rend(); ++it)
        {
            if (it->elementStorage != nullptr && nv.Storage == it->elementStorage)
                continue;
            if (contains(nv.Storage, it->collectionStorage)
                || contains(nv.Storage, it->collectionValue))
                return true;
        }
        return false;
    }

/*
 * FORMOVE: run `code` through the declaration path, as written at `loop`. `declSpec` is the loop's own
 * type for a `name = init` declarator (`name` is the loop identifier); without it `code` is a whole
 * declaration.
 */
void MainListener::DeclareForInElement(antlr4::ParserRuleContext* loop, antlr4::Token* name,
        CFlatParser::DeclarationSpecifiersContext* declSpec, const std::string& code)
{
        auto parse = std::make_unique<ForInDeclParse>();
        parse->input = std::make_unique<antlr4::ANTLRInputStream>(code);
        parse->lexer = std::make_unique<CFlatLexer>(parse->input.get());
        parse->tokens = std::make_unique<antlr4::CommonTokenStream>(parse->lexer.get());
        parse->parser = std::make_unique<CFlatParser>(parse->tokens.get());
        MemoizedParserATNSimulator::Install(*parse->parser);
        parse->tokens->fill();
        CFlatParser::InitDeclaratorListContext* initDecl = nullptr;
        CFlatParser::DeclarationContext* declaration = nullptr;
        if (declSpec != nullptr)
            initDecl = parse->parser->initDeclaratorList();
        else
            declaration = parse->parser->declaration();
        // Diagnostics, debug lines and token-index analyses all belong to the loop header.
        auto* at = loop->getStart();
        for (auto* token : parse->tokens->getTokens())
            if (auto* common = dynamic_cast<antlr4::CommonToken*>(token))
            {
                common->setLine(at->getLine());
                common->setCharPositionInLine(at->getCharPositionInLine());
                common->setTokenIndex(at->getTokenIndex());
            }
        if (initDecl != nullptr)
            if (auto* declared = dynamic_cast<antlr4::CommonToken*>(initDecl->getStart()))
            {
                declared->setLine(name->getLine());
                declared->setCharPositionInLine(name->getCharPositionInLine());
                declared->setTokenIndex(name->getTokenIndex());
            }
        auto* compiler = Compiler(loop);
        compiler->SetCurrentDebugLocation(at->getLine());
        if (declaration != nullptr)
        {
            declaration->parent = loop;
            ParseDeclaration(declaration);
        }
        else
        {
            initDecl->parent = loop;
            ParseDeclaration(declSpec, initDecl, "");
        }
        forInDeclParses_.push_back(std::move(parse));
        // End of a full expression, as after any block item.
        ProcessPlusPlus();
        compiler->FlushOwnedTemps();
        compiler->FlushIndirectNullSets();
    }

void MainListener::ParseBlockItemList(CFlatParser::BlockItemListContext* ctx) {
        auto* enumBackend = Compiler(ctx);
        // The function guard owns its outer body frame through deferred sink inference.
        auto* compound = RuleAs<CFlatParser::CompoundStatementContext>(ctx->parent);
        const bool isFunctionBody = compound != nullptr
            && RuleAs<CFlatParser::FunctionDefinitionContext>(compound->parent) != nullptr;
        std::optional<LLVMBackend::AliasScopeGuard> aliasScope;
        if (!isFunctionBody && !IsStatementIfConstArm(compound))
            aliasScope.emplace(enumBackend);
        std::string enumScope = enumBackend->activeLocalEnumFunction_;
        if (!enumScope.empty())
        {
            enumScope += "@" + std::to_string(ctx->getStart()->getLine()) + ":"
                + std::to_string(ctx->getStart()->getCharPositionInLine());
            enumBackend->activeLocalEnumScopes_.push_back(std::move(enumScope));
        }
        struct LocalEnumBlockScope
        {
            LLVMBackend* backend;
            bool active;
            ~LocalEnumBlockScope() { if (active) backend->activeLocalEnumScopes_.pop_back(); }
        } localEnumBlockScope{ enumBackend, !enumBackend->activeLocalEnumFunction_.empty() };
        auto blockItems = ctx->blockItem();

        // Unreachable-code hint (LSP only): a direct return/break/continue ends the
        // block, so the items after it are dead - but only up to the next label. A
        // `case:`/`default:`/goto label is a fresh entry point, so a switch body (whose
        // arms each end in `break;`) has no dead code at all. Report each dead run and
        // let normal codegen proceed unchanged (the loop below reopens a dead block).
        if (auto* compiler = Compiler(ctx); compiler->HasHintRegionSink())
        {
            auto isLabel = [](CFlatParser::BlockItemContext* item)
            {
                auto* stmt = item->statement();
                return stmt != nullptr && stmt->labeledStatement() != nullptr;
            };

            for (size_t i = 0; i + 1 < blockItems.size(); ++i)
            {
                auto* stmt = blockItems[i]->statement();
                if (!stmt || stmt->jumpStatement() == nullptr) continue;

                size_t deadEnd = i + 1;
                while (deadEnd < blockItems.size() && !isLabel(blockItems[deadEnd]))
                    ++deadEnd;

                if (deadEnd > i + 1)
                {
                    auto* startTok = blockItems[i + 1]->getStart();
                    auto* stopTok  = blockItems[deadEnd - 1]->getStop();
                    int endCol = (int)stopTok->getCharPositionInLine()
                               + (int)stopTok->getText().size();
                    compiler->ReportHintRegion(
                        (int)startTok->getLine(), (int)startTok->getCharPositionInLine(),
                        (int)stopTok->getLine(), endCol,
                        "unreachable code");
                }
                // Resume past the label that revives the block (it can never itself be a
                // direct jump item, so skipping it as a candidate loses nothing).
                i = deadEnd;
            }
        }

        auto recordSkippedSwitchLocal = [&](llvm::Value* value)
        {
            if (switchStack.empty()) return;
            auto* storage = llvm::dyn_cast_or_null<llvm::AllocaInst>(value);
            if (storage == nullptr || storage->getFunction() != enumBackend->builder->GetInsertBlock()->getParent()
                || storage->getParent() != &storage->getFunction()->getEntryBlock())
                return;
            auto* namedVar = enumBackend->FindVariableByStorage(storage);
            if (namedVar == nullptr) return;
            for (auto& switchCtx : switchStack)
            {
                auto found = std::find_if(switchCtx.skippedLocalDefaults.begin(),
                    switchCtx.skippedLocalDefaults.end(),
                    [&](const SwitchContext::SkippedLocalDefault& item) { return item.storage == storage; });
                if (found == switchCtx.skippedLocalDefaults.end())
                    switchCtx.skippedLocalDefaults.push_back({ storage, namedVar->RawArrayLengthStorage,
                        namedVar->OwnFlag, namedVar->RarePtrs.get().ConditionalDropFlag });
            }
        };

        for (const auto& blockItem : blockItems)
        {
            auto decl = blockItem->declaration();
            auto statement = blockItem->statement();
            auto usingDecl = blockItem->usingDeclaration();
            auto destructuring = blockItem->destructuringDeclaration();

            auto* compiler = Compiler(blockItem);
            expectErrorRecoveryBlock_ = nullptr;
            compiler->ResolveProvenBorrowSinks();   // the previous item's calls are all emitted

            // Dead code after a return/break/continue (typically one nested in a compound
            // block or an `if const` arm, which inline into this block): the insert block is
            // already terminated, so reopen emission in a fresh unreachable block. A
            // `case:`/`default:` label switches blocks itself - a block injected here would be
            // left empty and unterminated - so leave those to the labeled-statement path.
            if (compiler->IsBlockTerminated()
                && !(statement != nullptr && statement->labeledStatement() != nullptr))
                compiler->ReopenAfterTerminator();

            if (decl != nullptr)
            {
                compiler->SetCurrentDebugLocation(decl->getStart()->getLine());
                for (const auto& [name, storage] : ParseDeclaration(decl))
                    recordSkippedSwitchLocal(storage);
            }
            else if (statement != nullptr)
            {
                ParseStatement(statement);
            }
            else if (usingDecl != nullptr)
            {
                compiler->SetCurrentDebugLocation(usingDecl->getStart()->getLine());
                ParseUsingDeclaration(usingDecl);
            }
            else if (destructuring != nullptr)
            {
                compiler->SetCurrentDebugLocation(destructuring->getStart()->getLine());
                ParseDestructuringDeclaration(destructuring);
                for (auto* entry : destructuring->destructuringEntry())
                {
                    auto* identifier = entry->Identifier();
                    if (identifier == nullptr) continue;
                    auto storage = compiler->FindVariableStorageForViewAnalysis(identifier->getText());
                    recordSkippedSwitchLocal(storage.Storage);
                }
            }

            // End of a full expression: land pending postfix ++/-- (destructuring has no own flush),
            // free owned temps no named local or move param claimed (e.g. a chained concat's `a + b`).
            ProcessPlusPlus();
            compiler->FlushOwnedTemps();
            compiler->FlushIndirectNullSets();
            // A guarded temp destructor may move insertion to its unconditional continuation block.
            // Keep same-block alias rebind proofs aligned with that completed block item.
            if (!compiler->stackNamedVariable.empty())
                for (auto& [name, nv] : compiler->stackNamedVariable.back().namedVariable)
                    if (nv.IsAliasBorrow)
                        RecordAliasBorrowDeclBlock(compiler, nv);
        }
        enumBackend->ResolveProvenBorrowSinks();
    }

void MainListener::EnsureTupleInstantiated(const std::string& mangledName) {
        if (!instantiatedGenerics.count(mangledName) && !genericStructTemplates.count("tuple"))
            return;  // tuple.cb not imported - nothing to instantiate from
        auto it = tupleTypeArgs.find(mangledName);
        if (it == tupleTypeArgs.end())
            return;
        // A generic template's signature names unbound type parameters: nested tuples wait for the instance.
        if (genericTemplateSignatureDepth_ > 0)
            return;
        if (!instantiatedGenerics.count(mangledName))
        {
            QueuePendingInstantiation("tuple", it->second, mangledName);
            instantiatedGenerics.insert(mangledName);
        }
        LLVMBackend::BuilderStateGuard savedState(Compiler());
        ProcessPendingInstantiations();
    }

// True when `node` is a select (`c ? a : b` or `a ?? b`), through any parentheses.
static bool IsSelectExpression(antlr4::tree::ParseTree* node)
{
    while (auto* rule = dynamic_cast<antlr4::ParserRuleContext*>(node))
    {
        if (dynamic_cast<CFlatParser::ConditionalExpressionContext*>(rule) != nullptr
            && rule->children.size() > 1)
            return true;
        if (rule->children.size() == 1) node = rule->children[0];
        else if (dynamic_cast<CFlatParser::PrimaryExpressionContext*>(rule) != nullptr
            && rule->children.size() == 3 && rule->children[0]->getText() == "(") node = rule->children[1];
        else return false;
    }
    return false;
}

// True when the value of `node` still belongs to a named place: a name, a field or element, `*p`,
// or a select with such an arm (through parentheses). Calls, literals, `move` and other computed
// values are temporaries. A select is borrowed when any arm names a place.
static bool NamesBorrowedPlace(antlr4::tree::ParseTree* node)
{
    if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(node))
        return terminal->getSymbol()->getType() == CFlatParser::Identifier;
    auto* rule = dynamic_cast<antlr4::ParserRuleContext*>(node);
    if (rule == nullptr) return false;
    const auto& kids = rule->children;
    if (dynamic_cast<CFlatParser::ConditionalExpressionContext*>(rule) != nullptr)
    {
        if (kids.size() == 5) return NamesBorrowedPlace(kids[2]) || NamesBorrowedPlace(kids[4]);
        if (kids.size() == 3) return NamesBorrowedPlace(kids[0]) || NamesBorrowedPlace(kids[2]);
    }
    if (kids.size() == 1) return NamesBorrowedPlace(kids[0]);
    if (dynamic_cast<CFlatParser::PostfixExpressionContext*>(rule) != nullptr && kids.size() >= 2)
    {
        // The last suffix decides: `a[i]`, `s.f`, `f().g` are places; a call, `++` or `--` is a value.
        const std::string last = kids.back()->getText();
        return last != ")" && last != "++" && last != "--";
    }
    if (dynamic_cast<CFlatParser::UnaryExpressionContext*>(rule) != nullptr && kids.size() == 2)
        return kids[0]->getText() == "*";
    if (dynamic_cast<CFlatParser::PrimaryExpressionContext*>(rule) != nullptr && kids.size() == 3)
    {
        if (kids[0]->getText() == "(") return NamesBorrowedPlace(kids[1]);
        return kids[1]->getText() == "::"; // `global::name`
    }
    return false;
}

void MainListener::ParseDestructuringDeclaration(CFlatParser::DestructuringDeclarationContext* ctx) {
        auto* compiler = Compiler(ctx);

        // Evaluate the RHS once
        auto rhsNV = ParseAssignmentExpressionNamed(ctx->assignmentExpression());
        std::string rhsType = rhsNV.TypeAndValue.TypeName;

        // Verify the RHS is a tuple type through the shared mangling owner.
        if (MangledBase(rhsType) != "tuple")
        {
            LogErrorContext(ctx, std::format("Destructuring requires a tuple type, got '{}'",
                SpellType(*compiler, rhsNV.TypeAndValue)));
            return;
        }

        // A tuple reached only via a return type (its producer not yet code-generated, e.g. defined
        // below this destructure) has a registered shell but no fields yet. Instantiate them now
        // from the type args recorded when the shell was named.
        if (compiler->GetDataStructure(rhsType).StructFields.empty())
            EnsureTupleInstantiated(rhsType);

        auto* structType = compiler->GetDataStructureType(rhsType);
        if (!structType)
        {
            LogErrorContext(ctx, std::format("Tuple type '{}' is not fully instantiated",
                SpellType(*compiler, rhsNV.TypeAndValue)));
            return;
        }

        // A literal owns its elements once prepared, so its fields transfer like a call result's.
        if (rhsNV.IsTupleLiteral)
            PrepareTupleLiteralStringsForAdoption(rhsNV, ctx->assignmentExpression());

        // Load the tuple value into a temporary alloca so we can GEP its fields
        llvm::Value* tupleAlloca = rhsNV.Storage;
        if (!tupleAlloca)
        {
            // RHS was a value not stored - create a temp alloca
            tupleAlloca = compiler->CreateAlloca(structType);
            compiler->builder->CreateStore(LoadNamedVariable(rhsNV), tupleAlloca);
        }

        const auto& structData = compiler->GetDataStructure(rhsType);
        const bool tupleSourceIsOwnedTemp = compiler->IsOwnedTempValue(rhsNV);
        // `c ? t : u` over two names borrows the arm taken: its fields are not temporaries.
        const bool sourceIsNamedSelect = IsSelectExpression(ctx->assignmentExpression())
            && NamesBorrowedPlace(ctx->assignmentExpression());
        const bool tupleSourceIsTemporary = (rhsNV.IsRvalue
            || tupleSourceIsOwnedTemp
            || rhsNV.Storage == nullptr
            || (rhsNV.IsTupleLiteral && rhsNV.TupleStagePrepared))
            && !sourceIsNamedSelect;
        auto entries = ctx->destructuringEntry();

        if (entries.size() != structData.StructFields.size())
        {
            LogErrorContext(ctx, std::format("Destructuring arity mismatch: {} variables for {} fields",
                entries.size(), structData.StructFields.size()));
            return;
        }

        // Declare each variable and load from the corresponding item_i field
        for (size_t i = 0; i < entries.size(); i++)
        {
            auto* entry = entries[i];
            std::string varName = entry->Identifier()->getText();

            std::string fieldName = "item_" + std::to_string(i);
            unsigned fieldIdx = 0;
            for (const auto& f : structData.StructFields)
            {
                if (f.VariableName == fieldName) break;
                fieldIdx++;
            }

            const auto& fieldType = structData.StructFields[fieldIdx];
            auto* gep = compiler->CreateStructGEP(structType, tupleAlloca, fieldIdx);
            auto* fieldLLVMType = compiler->GetType(fieldType);

            // A temporary's discarded field has no named owner to release it at scope exit.
            if (entry->declarationSpecifiers() == nullptr && varName == "_")
            {
                if (tupleSourceIsTemporary)
                {
                    LLVMBackend::NamedVariable discarded;
                    discarded.TypeAndValue = fieldType;
                    discarded.Storage = gep;
                    discarded.BaseType = fieldLLVMType;
                    discarded.IsOwning = fieldType.IsUnique;
                    compiler->DropValue(discarded);
                    compiler->builder->CreateStore(
                        llvm::Constant::getNullValue(fieldLLVMType), gep);
                }
                continue;
            }

            // Two entry forms: `T name` (explicit type) or a bare `name` whose type is inferred
            // from the corresponding tuple field. A bare identifier other than `_` always infers.
            LLVMBackend::TypeAndValue declType = static_cast<LLVMBackend::TypeAndValue>(structData.StructFields[fieldIdx]);
            if (entry->declarationSpecifiers() != nullptr)
            {
                // A spelled `unique T*` binder takes the core unique<T> wrapper its field holds.
                const bool spelledUnique = entry->declarationSpecifiers()->getText().find("unique") != std::string::npos;
                LocalDeclGuard localDecl(inLocalDecl_,
                    spelledUnique || compiler->HasTypeAnnotation(fieldType.TypeName, "unique"));
                declType = static_cast<LLVMBackend::TypeAndValue>(
                    ParseDeclarationSpecifiers(entry->declarationSpecifiers()));
                // A spelled unique binder queues its wrapper instance: it must exist before the binding uses it.
                if (spelledUnique)
                {
                    LLVMBackend::BuilderStateGuard savedState(Compiler());
                    ProcessPendingInstantiations();
                }
            }
            if ((declType.TypeName == "var" || declType.TypeName == "auto")
                && !compiler->IsDataStructure(declType.TypeName))
                declType = fieldType;
            // A named tuple keeps the owner of a resource field: taking it needs `move`. A copyable owner
            // is copied below; a field with no destructor is a plain copy of its bits.
            if (!tupleSourceIsTemporary && !rhsNV.TypeAndValue.IsMove && !fieldType.Pointer && !declType.Pointer
                && compiler->IsOwningValueType(fieldType.TypeName) && !compiler->IsCopyableType(fieldType.TypeName)
                && compiler->HasNonTrivialDestructor(fieldType.TypeName))
            {
                if (sourceIsNamedSelect)
                    LogErrorContext(ctx, compiler->LocalizeMessage(
                        "cannot initialize {} '{}' from a borrowed value - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call",
                        { SpellType(*compiler, fieldType), varName }));
                else
                    LogErrorContext(ctx, compiler->LocalizeMessage(
                        "cannot initialize {} '{}' from borrowed value '{}' - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call",
                        { SpellType(*compiler, fieldType), varName, rhsNV.TypeAndValue.VariableName }));
                return;
            }

            llvm::Value* fieldVal = compiler->builder->CreateLoad(fieldLLVMType, gep);
            // A raw pointer binder over a unique field borrows the pointer the wrapper holds; a unique
            // binder over a raw field adopts it, as a plain `unique N* p = t.item_1;` does.
            if (fieldType.Pointer == false && compiler->IsCoreUniqueType(fieldType.TypeName) && declType.Pointer)
            {
                if (tupleSourceIsTemporary)
                {
                    LogErrorContext(ctx, "cannot bind a field taken from a temporary to a local; its buffer is "
                        "owned elsewhere and would be freed out from under the local. Bind the whole call "
                        "result first (e.g. `auto t = ...;`) or use '.copy()' for an independent copy.");
                    return;
                }
                auto* wrapperPtr = compiler->builder->CreateStructGEP(fieldLLVMType, gep, 0);
                fieldVal = compiler->builder->CreateLoad(compiler->builder->getPtrTy(), wrapperPtr);
                fieldLLVMType = compiler->builder->getPtrTy();
            }
            else if (!declType.Pointer && compiler->IsCoreUniqueType(declType.TypeName) && fieldType.Pointer)
            {
                // A raw field of a named tuple is borrowed: its owner may be a local that still frees it.
                if (!tupleSourceIsTemporary && !rhsNV.TypeAndValue.IsMove)
                {
                    LogErrorContext(ctx, compiler->LocalizeMessage(
                        "cannot initialize {} '{}' from a borrowed value - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call",
                        { SpellType(*compiler, declType), varName }));
                    return;
                }
                fieldLLVMType = compiler->GetType(declType);
            }

            // A named tuple keeps ownership of its fields, so copy copyable owners into locals.
            // Temporary tuples transfer bound fields and clear their source slots.
            // A closure type has two spellings (the fat pointer and the encoded signature), so its
            // layout decides there, not the name.
            const bool closureField = fieldVal->getType() == compiler->GetClosureFatPtrType();
            const bool sameFieldType = (closureField || declType.TypeName == fieldType.TypeName)
                && declType.Pointer == fieldType.Pointer
                && declType.IsArrayView == fieldType.IsArrayView;
            if (!tupleSourceIsTemporary && !rhsNV.TypeAndValue.IsMove && sameFieldType
                && !fieldType.Pointer && !fieldType.IsArrayView
                && fieldVal->getType()->isStructTy())
            {
                if (fieldType.TypeName == "string")
                    fieldVal = compiler->EmitOwnedStringDeepCopy(fieldVal);
                else if (closureField)
                {
                    LLVMBackend::NamedVariable copySource;
                    copySource.Storage = gep;
                    copySource.BaseType = fieldLLVMType;
                    copySource.TypeAndValue = fieldType;
                    fieldVal = CloneClosureFromNamedSource(copySource, fieldVal, ctx);
                }
                else if (compiler->IsOwningValueType(fieldType.TypeName)
                    && compiler->IsCopyableType(fieldType.TypeName))
                {
                    LLVMBackend::NamedVariable copySource;
                    copySource.Storage = gep;
                    copySource.BaseType = fieldLLVMType;
                    copySource.TypeAndValue = fieldType;
                    fieldVal = EmitCopyableOwnerCopy(copySource, fieldVal, ctx);
                }
            }

            // Allocate and store into the new variable
            auto* alloca = compiler->CreateAlloca(fieldLLVMType);
            compiler->builder->CreateStore(fieldVal, alloca);
            if (tupleSourceIsTemporary)
                compiler->builder->CreateStore(llvm::Constant::getNullValue(fieldLLVMType), gep);

            declType.VariableName = varName;
            LLVMBackend::NamedVariable namedVar;
            namedVar.TypeAndValue = declType;
            namedVar.Storage = alloca;
            namedVar.BaseType = fieldLLVMType;
            compiler->SetStackVariable(varName, namedVar);
            compiler->RecordMoveGenBind(varName); // fresh tuple-destructure binding
        }

        if (tupleSourceIsOwnedTemp)
            compiler->UnregisterOwnedStructTemp(tupleAlloca);
    }

static bool GenericTypeSwitchCaseName(
    CFlatParser::ConstantExpressionContext* expression,
    std::string& base,
    CFlatParser::GenericTypeParametersContext*& typeParams)
{
        base.clear();
        typeParams = nullptr;
        auto* postfix = SolePostfixExpressionShape(expression);
        if (postfix == nullptr) return false;
        auto* primary = postfix->primaryExpression();
        if (primary == nullptr || primary->genericIdentifier() == nullptr
            || primary->genericIdentifier()->Identifier() == nullptr)
            return false;
        auto* root = primary->genericIdentifier();
        base = root->Identifier()->getText();
        if (root->genericTypeParameters() != nullptr)
        {
            if (postfix->children.size() != 1) return false;
            typeParams = root->genericTypeParameters();
            return true;
        }

        auto members = postfix->memberNameToken();
        if (members.empty() || postfix->expression().size() != 0
            || postfix->argumentExpressionList().size() != 0
            || postfix->Arrow().size() != 0 || postfix->QuestionDot().size() != 0
            || postfix->Dot().size() != members.size())
            return false;
        size_t memberIndex = 0;
        for (size_t i = 1; i < postfix->children.size(); ++i)
        {
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]))
            {
                if (terminal->getSymbol()->getType() != CFlatParser::Dot) return false;
                continue;
            }
            if (auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i]))
            {
                base += "." + member->getText();
                ++memberIndex;
                continue;
            }
            if (auto* params = RuleAs<CFlatParser::GenericTypeParametersContext>(postfix->children[i]))
            {
                if (typeParams != nullptr || memberIndex != members.size()) return false;
                typeParams = params;
                continue;
            }
            return false;
        }
        return memberIndex == members.size() && typeParams != nullptr;
    }

void MainListener::CollectCasesFromStatement(CFlatParser::StatementContext* stmt, SwitchContext& ctx) {
        auto* compiler = Compiler(stmt);
        if (!stmt) return;
        auto labeled = stmt->labeledStatement();
        if (!labeled) return;

        auto rejectDuplicateTypeCase = [&](const std::string& typeName) {
            for (const auto& [_, entry] : ctx.caseMap)
                if (entry.isTypeCase && entry.typeCaseName == typeName)
                    LogErrorContext(labeled, std::format("duplicate type case '{}' in switch",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
        };

        // A second default (or `_` arm) would overwrite the first block and leave it unterminated.
        auto rejectDuplicateDefault = [&]() {
            if (ctx.defaultBlock != nullptr)
                LogErrorContext(labeled, "duplicate default label in switch");
        };

        bool hasArrow = labeled->FatArrow() != nullptr;

        // Reject mixing C-style (:) and arm-style (=>) cases in the same switch.
        if (hasArrow && !ctx.caseMap.empty() && !ctx.isArmStyle)
            LogErrorContext(labeled, "cannot mix ':' and '=>' cases in the same switch");
        if (!hasArrow && !ctx.caseMap.empty() && ctx.isArmStyle)
            LogErrorContext(labeled, "cannot mix ':' and '=>' cases in the same switch");
        if (hasArrow)
            ctx.isArmStyle = true;

        if (labeled->Case())
        {
            // Arm-style type pointer case: case TypeName* optVar => body
            if (labeled->typeSpecifier() && labeled->pointer())
            {
                auto* typeSpec = labeled->typeSpecifier();
                std::string genericBase;
                auto* genericParams = GenericSpecOf(typeSpec, genericBase);
                std::string typeName;
                std::string resolvedTypeName;
                if (genericParams != nullptr)
                {
                    typeName = ParseGenericTypeName(genericParams, genericBase, labeled, typeSpec, true);
                    resolvedTypeName = compiler->ResolveTypeAlias(typeName);
                }
                else
                {
                    PrimitiveTypeError typeError;
                    typeName = CanonicalTypeSpecifierText(
                        typeSpec, labeled->multiWordTypeSuffix(), false, &typeError);
                    if (HasPrimitiveTypeError(typeError))
                        LogErrorContext(labeled, LocalizePrimitiveTypeError(compiler, typeError));
                    resolvedTypeName = compiler->ResolveQualifiedName(typeName);
                    if (compiler->HasInterface(typeName))
                        resolvedTypeName = compiler->ResolveInterfaceName(typeName);
                    else
                        resolvedTypeName = compiler->ResolveTypeAlias(resolvedTypeName);
                }
                std::string boundVar = labeled->Identifier() ? labeled->Identifier()->getText() : "";
                bool isStruct = compiler->dataStructures.count(resolvedTypeName) > 0;
                bool isInterface = compiler->HasInterface(resolvedTypeName);
                if (!isStruct && !isInterface)
                    LogErrorContext(labeled, std::format("'{}' is not a known struct or interface type",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
                if (!ctx.isTypeSwitch && !ctx.caseMap.empty())
                    LogErrorContext(labeled, "cannot mix type cases with constant cases in a switch");
                rejectDuplicateTypeCase(resolvedTypeName);
                ctx.isTypeSwitch = true;
                ctx.caseMap[labeled] = { nullptr, nullptr, compiler->CreateBasicBlock("switchTypeCase"), true, resolvedTypeName, boundVar, true };
                return;
            }

            // C-style or arm-style value/type case via constantExpression
            auto constExpr = labeled->constantExpression();
            if (!constExpr)
            {
                LogErrorContext(labeled, "case must have an expression");
                return;
            }

            std::string exprText = constExpr->getText();
            std::string resolvedExprText;
            std::string genericBase;
            CFlatParser::GenericTypeParametersContext* genericParams = nullptr;
            bool genericTypeCase = GenericTypeSwitchCaseName(constExpr, genericBase, genericParams);
            if (genericTypeCase)
            {
                const std::string enclosingScope = !structScopeStack.empty() ? structScopeStack.back()
                    : EnclosingAggregateScopeFromContext(compiler, genericParams);
                const std::string resolvedBase = ResolveGenericTemplateBaseAtScope(
                    compiler, genericBase, enclosingScope, genericParams, genericBase);
                genericTypeCase = compiler->AnyGenericTypeTemplateNamed(resolvedBase);
                if (genericTypeCase)
                    resolvedExprText = compiler->ResolveTypeAlias(ParseGenericTypeName(
                        genericParams, genericBase, labeled, nullptr, true));
            }
            if (!genericTypeCase)
            {
                resolvedExprText = compiler->ResolveQualifiedName(exprText);
                if (compiler->HasInterface(exprText))
                    resolvedExprText = compiler->ResolveInterfaceName(exprText);
                else
                    resolvedExprText = compiler->ResolveTypeAlias(resolvedExprText);
            }
            bool isStruct = compiler->dataStructures.count(resolvedExprText) > 0;
            bool isInterface = compiler->HasInterface(resolvedExprText);

            // _ is a soft wildcard in arm-style switches - register as both default and caseMap entry
            // so ParseStatement can locate this labeled node and emit the arm body with auto-jump.
            if (hasArrow && exprText == "_")
            {
                rejectDuplicateDefault();
                ctx.defaultBlock = compiler->CreateBasicBlock("switchDefault");
                ctx.caseMap[labeled] = { nullptr, nullptr, ctx.defaultBlock, false, "", "", true };
                return;
            }

            if (isStruct || isInterface)
            {
                if (!ctx.isTypeSwitch && !ctx.caseMap.empty())
                    LogErrorContext(labeled, "cannot mix type cases with constant cases in a switch");
                rejectDuplicateTypeCase(resolvedExprText);
                ctx.isTypeSwitch = true;
                ctx.caseMap[labeled] = { nullptr, nullptr, compiler->CreateBasicBlock("switchTypeCase"), true, resolvedExprText, "", hasArrow };
                if (!hasArrow) CollectCasesFromStatement(labeled->statement(), ctx);
            }
            else
            {
                if (ctx.isTypeSwitch)
                    LogErrorContext(labeled, "cannot mix constant cases with type cases in a switch");

                LLVMBackend::TypedValue typedVal;
                llvm::Value* rawVal = nullptr;
                const std::string caseText = constExpr->getText();
                const bool hasGroupedControl = caseText.find("&&") != std::string::npos
                    || caseText.find("||") != std::string::npos
                    || caseText.find('?') != std::string::npos;
                auto literalControlOnly = [&](auto&& self, antlr4::tree::ParseTree* node) -> bool {
                    if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
                        cast != nullptr && cast->castTypeName() != nullptr)
                        return false;
                    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node);
                        terminal != nullptr
                        && terminal->getSymbol()->getType() == CFlatParser::Identifier)
                        return false;
                    for (auto* child : node->children)
                        if (!self(self, child)) return false;
                    return true;
                };
                auto foldedCase = hasGroupedControl && literalControlOnly(
                    literalControlOnly, constExpr->conditionalExpression())
                    ? FoldCompileTimeInt(compiler, constExpr->conditionalExpression())
                    : std::nullopt;
                if (foldedCase)
                {
                    // A syntax-folded case must not emit branch blocks into the enclosing function.
                    typedVal.value = llvm::ConstantInt::getSigned(
                        llvm::Type::getInt32Ty(*compiler->context), *foldedCase);
                    lastNumberLiteralIsBitPattern = false;
                    rawVal = typedVal.value;
                }
                else
                {
                    const EmissionMark caseMark = MarkEmission(*compiler->builder);
                    bool pendingPostfix = false;
                    {
                        // A postfix ++/-- is deferred to the statement's end; isolate it so it is seen.
                        PendingPostfixScope postfixScope(this);
                        AdlSuppressScope constantFold(nativeConstantFoldDepth_, true);
                        typedVal = ParseConditionalExpression(constExpr->conditionalExpression());
                        pendingPostfix = !PlusPlus.empty();
                    }
                    rawVal = typedVal.value;
                    // `case (int)E.A++:` folds to the old value but writes the enumerator: not constant.
                    if (pendingPostfix || EmittedSideEffect(caseMark)) rawVal = nullptr;
                }
                auto* val = llvm::dyn_cast_or_null<llvm::ConstantInt>(rawVal);
                // An enum member (or a const global) reads back as a load from a constant global,
                // not a ConstantInt; fold it with the same lookup `if const` uses.
                if (!val && rawVal != nullptr && rawVal->getType()->isIntegerTy())
                {
                    uint64_t folded = 0;
                    if (TryFoldConstInt(rawVal, folded, &constFoldableGlobals_,
                                        &compiler->ImportedEnumeratorGlobals()))
                    {
                        val = llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(
                            llvm::cast<llvm::IntegerType>(rawVal->getType()), folded, true));
                        // The label's signedness is the DECLARED type of the global it came from
                        // (an enum resolves to its backing type), not the load's IR type.
                        if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(rawVal))
                            if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(ld->getPointerOperand()))
                            {
                                auto nv = compiler->GetGlobalVariableNV(std::string(gv->getName()));
                                LLVMBackend::TypeAndValue probe;
                                probe.TypeName = compiler->ResolveFuncPtrTypeSpelling(nv.TypeAndValue.TypeName);
                                if (probe.IsUnsignedInteger() != -1)
                                    typedVal.isUnsigned = true;
                            }
                        rawVal = val;
                    }
                }
                // A const local is a load of its slot here; its declaration-time value is the one
                // `int[z]` reads (ConstFoldInt, via FoldCaseLabelConstant), typed as the load.
                if (!val && rawVal != nullptr)
                    if (auto* intTy = llvm::dyn_cast<llvm::IntegerType>(rawVal->getType()))
                        if (auto folded = FoldCaseLabelConstant(compiler, constExpr->conditionalExpression()))
                            val = llvm::ConstantInt::get(intTy, static_cast<uint64_t>(*folded), true,
                                                         /*ImplicitTrunc*/ true);
                llvm::Constant* strLit = nullptr;
                if (!val)
                {
                    strLit = llvm::dyn_cast_or_null<llvm::Constant>(rawVal);
                    if (strLit && compiler->IsStringLiteralConstant(strLit))
                        ctx.isStringSwitch = true;
                    else
                        LogErrorContext(labeled, "case value must be a constant integer or string literal");
                }
                // An unsuffixed hex literal in [2^31, 2^32) folds to a signed value keeping its bit
                // pattern; a label that IS that literal is the unsigned pattern.
                bool labelIsUnsigned = typedVal.isUnsigned
                    || (val && val->getBitWidth() == 1)  // `case 2 < 3:` / `case true:` is C's int 1, not i1 -1
                    || (val && val->isNegative() && lastNumberLiteralIsBitPattern
                        && val->getBitWidth() == lastNumberLiteralWidth
                        && val->getValue().getZExtValue() == lastNumberLiteralBits);
                ctx.caseMap[labeled] = { val, strLit, compiler->CreateBasicBlock("switchCase"), false, "", "", hasArrow, labelIsUnsigned };
                if (!hasArrow) CollectCasesFromStatement(labeled->statement(), ctx);
            }
        }
        else if (labeled->Default())
        {
            rejectDuplicateDefault();
            ctx.defaultBlock = compiler->CreateBasicBlock("switchDefault");
            if (!hasArrow) CollectCasesFromStatement(labeled->statement(), ctx);
        }
    }

CFlatParser::PostfixExpressionContext* MainListener::FindFirstCall(antlr4::tree::ParseTree* node) {
        if (node == nullptr) return nullptr;
        if (auto* pf = RuleAs<CFlatParser::PostfixExpressionContext>(node))
            if (!pf->argumentExpressionList().empty())
                return pf;
        for (auto* child : node->children)
            if (auto* found = FindFirstCall(child))
                return found;
        return nullptr;
    }

void MainListener::ScanComparisons(antlr4::tree::ParseTree* node, bool& hasRelational, bool& hasEquality) {
        if (node == nullptr) return;
        if (operatorlevel::HasOperator(node))
        {
            if (RuleAs<CFlatParser::RelationalExpressionContext>(node) != nullptr
                || RuleAs<CFlatParser::SpaceshipExpressionContext>(node) != nullptr) hasRelational = true;
            if (RuleAs<CFlatParser::EqualityExpressionContext>(node) != nullptr) hasEquality = true;  // == !=
        }
        for (auto* child : node->children)
            ScanComparisons(child, hasRelational, hasEquality);
    }

bool MainListener::ConditionIsSentinel(antlr4::tree::ParseTree* node) {
        bool hasRelational = false, hasEquality = false;
        ScanComparisons(node, hasRelational, hasEquality);
        return hasEquality && !hasRelational;
    }

void MainListener::PrepareLoopConditionalDropFlags(CFlatParser::StatementContext* body) {
        auto* compiler = Compiler(body);
        std::function<void(antlr4::tree::ParseTree*)> prepareLoopMoves =
            [&](antlr4::tree::ParseTree* node) {
                if (node == nullptr
                    || RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr)
                    return;
                if (auto* context = TreeAs<antlr4::ParserRuleContext>(node))
                    RequireStackHeadroom(context);
                if (auto* move = RuleAs<CFlatParser::MoveExpressionContext>(node))
                {
                    auto* unary = move->unaryExpression();
                    auto* postfix = unary != nullptr ? unary->postfixExpression() : nullptr;
                    auto* primary = postfix != nullptr && postfix->children.size() == 1
                        ? postfix->primaryExpression() : nullptr;
                    auto* identifier = primary != nullptr
                        ? primary->genericIdentifier() : nullptr;
                    if (identifier != nullptr && identifier->genericTypeParameters() == nullptr)
                    {
                        const auto name = identifier->Identifier()->getText();
                        if (auto* namedVar = compiler->FindLiveNamedVariable(name))
                            compiler->EnsureLoopConditionalDropFlag(
                                *namedVar, !namedVar->ExplicitlyMovedNull);
                    }
                }
                for (auto* child : node->children)
                    prepareLoopMoves(child);
            };
        prepareLoopMoves(body);
    }

void MainListener::ParseControlledBody(CFlatParser::StatementContext* body) {
        auto* compiler = Compiler(body);
        OwnershipControlScope controlScope(compiler);
        CxxFactRegionScope factRegion(*this, false);
        ParseStatement(body);
        if (body != nullptr && body->compoundStatement() == nullptr)
            compiler->FlushOwnedTemps();
    }

llvm::AllocaInst* MainListener::FrameLocalDataPointer(llvm::Value* data,
                                            std::unordered_set<const llvm::Value*>& seen) {
        if (data == nullptr || !seen.insert(data).second) return nullptr;
        data = data->stripPointerCasts();
        // An element/field address (`arr[0] as IShape`) is frame-local iff its base is.
        while (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(data))
            data = gep->getPointerOperand()->stripPointerCasts();
        // A '?:' arrives as a join of the two arms' data pointers. It dangles if EITHER arm
        // does, so the first frame-local incoming decides it.
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(data))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (auto* slot = FrameLocalDataPointer(phi->getIncomingValue(i), seen)) return slot;
            return nullptr;
        }
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(data))
        {
            if (auto* slot = FrameLocalDataPointer(sel->getTrueValue(), seen)) return slot;
            return FrameLocalDataPointer(sel->getFalseValue(), seen);
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(data); load != nullptr && load->getType()->isPointerTy())
        {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()->stripPointerCasts());
            std::vector<llvm::Value*> reaching;
            if (slot == nullptr || !ReachingPointerSlotStores(slot, load->getParent(), load, reaching))
                return nullptr;
            for (llvm::Value* stored : reaching)
                if (auto* frame = FrameLocalDataPointer(stored, seen)) return frame;
            return nullptr;
        }
        return llvm::dyn_cast<llvm::AllocaInst>(data);
    }

void MainListener::CollectFatValueFields(llvm::Value* fatValue, unsigned index,
                               std::vector<llvm::Value*>& out,
                               std::unordered_set<const llvm::Value*>& seen) {
        if (fatValue == nullptr || !seen.insert(fatValue).second) return;
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(fatValue))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                CollectFatValueFields(phi->getIncomingValue(i), index, out, seen);
            return;
        }
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(fatValue))
        {
            CollectFatValueFields(sel->getTrueValue(), index, out, seen);
            CollectFatValueFields(sel->getFalseValue(), index, out, seen);
            return;
        }
        llvm::Value* agg = fatValue;
        while (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(agg))
        {
            if (iv->getNumIndices() == 1 && iv->getIndices()[0] == index)
            {
                out.push_back(iv->getInsertedValueOperand());
                return;
            }
            agg = iv->getAggregateOperand();
        }
        // The base of the chain folds to a constant once the vtable is inserted into undef,
        // so the vtable half usually lives here rather than in an insertvalue.
        if (auto* c = llvm::dyn_cast<llvm::Constant>(agg))
            if (auto* elem = c->getAggregateElement(index);
                elem != nullptr && !llvm::isa<llvm::UndefValue>(elem))
                out.push_back(elem);
    }

llvm::AllocaInst* MainListener::FrameLocalDataOfFatValue(llvm::Value* fatValue) {
        std::vector<llvm::Value*> dataPtrs;
        std::unordered_set<const llvm::Value*> seenFat, seenData;
        CollectFatValueFields(fatValue, 1u, dataPtrs, seenFat);
        for (auto* data : dataPtrs)
            if (auto* slot = FrameLocalDataPointer(data, seenData)) return slot;
        return nullptr;
    }

std::string MainListener::VTableOwnerName(llvm::GlobalVariable* vtable, LLVMBackend* compiler) {
        for (auto& [sName, sd] : compiler->dataStructures)
            for (auto& [iName, vt] : sd.VTables) if (vt == vtable) return sName;
        for (auto& [pName, pd] : compiler->programTable)
            for (auto& [iName, vt] : pd.VTables) if (vt == vtable) return pName;
        return "";
    }

std::string MainListener::BoxedStructNameOfFatValue(llvm::Value* fatValue, LLVMBackend* compiler) {
        std::vector<llvm::Value*> vtables;
        std::unordered_set<const llvm::Value*> seen;
        CollectFatValueFields(fatValue, 0u, vtables, seen);
        std::string found;
        for (auto* v : vtables)
        {
            auto* g = llvm::dyn_cast<llvm::GlobalVariable>(v->stripPointerCasts());
            std::string name = g != nullptr ? VTableOwnerName(g, compiler) : std::string();
            if (name.empty() || (!found.empty() && found != name)) return "";
            found = name;
        }
        return found;
    }

// The declared return type as the USER spelled it, for a return diagnostic. The bare
// TypeName drops the pointer / array-view suffix, which reads as a contradiction on `void*`.
static std::string CurrentReturnTypeSpelling(const LLVMBackend* compiler)
{
        if (compiler->currentFunctionReturnTypeName.empty()) return "a value";
        const auto& tv = compiler->currentFunctionReturnTV;
        // A closure/function-pointer return type is stored under its LOWERED name
        // ("__closure_fat_ptr"), which is not writable source - name the writable KIND instead,
        // the same elided spelling the lambda-inference diagnostic uses.
        if (tv.IsFunctionPointer) return tv.IsThinFnPtr() ? "function<...>" : "Lambda<...>";
        return SpellType(*compiler, tv);
    }

static std::string CurrentReturnBaseTypeSpelling(const LLVMBackend* compiler)
{
        if (compiler->currentFunctionReturnTypeName.empty()) return "a value";
        auto tv = compiler->currentFunctionReturnTV;
        tv.Pointer = false;
        tv.ElemPointer = false;
        tv.PointerDepth = 0;
        tv.IsArrayView = false;
        return SpellType(*compiler, tv);
    }

// A borrowing pointer-returning member call whose receiver slot is in this frame. The alias
// lifetime ruling treats all such receiver borrows like core unique<T>'s get()/operator->.
// A receiver that is itself such a call (h.inner().get()) is followed down to its slot.
bool MainListener::IsFrameOwnedBorrowingMemberCall(const LLVMBackend* compiler, llvm::Value* value)
{
        for (int depth = 0; depth < 16; ++depth)
        {
            auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
            if (call == nullptr || call->getCalledFunction() == nullptr || call->arg_size() == 0) return false;
            const auto* sym = compiler->FindSymbolForFunction(call->getCalledFunction());
            if (sym == nullptr || !sym->IsMethod || !sym->ReturnType.Pointer || sym->ReturnType.IsMove)
                return false;
            llvm::Value* receiver = call->getArgOperand(0)->stripPointerCasts();
            while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(receiver))
                receiver = gep->getPointerOperand()->stripPointerCasts();
            if (llvm::isa<llvm::AllocaInst>(receiver)) return true;
            value = receiver;
        }
        return false;
    }

std::string MainListener::ReturnUpcastStructName(const LLVMBackend::NamedVariable& nv) {
        if (!nv.TypeAndValue.TypeName.empty()) return nv.TypeAndValue.TypeName;
        if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(nv.BaseType)) return st->getName().str();
        return {};
    }

// T522: a frame verdict from provenance the model cannot follow names no local.
void MainListener::LogInterfaceReturnDangle(antlr4::ParserRuleContext* ctx, const std::string& structName,
                                  const std::string& ifaceName, bool unproven) {
        if (unproven)
        {
            LogErrorContext(ctx, UnprovenInterfaceReturnText(*Compiler(ctx), ifaceName));
            return;
        }
        if (structName.empty())
        {
            LogErrorContext(ctx, std::format("cannot return a local value as interface '{}' - "
                "the interface fat pointer would dangle once this function returns; "
                "allocate the object on the heap and return the pointer",
                SpellType(*Compiler(ctx), LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
            return;
        }
        LLVMBackend::TypeAndValue structType{ .TypeName = structName };
        LLVMBackend::TypeAndValue interfaceType{ .TypeName = ifaceName };
        LogErrorContext(ctx, std::format("cannot return local value '{}' as interface '{}' - "
            "the interface fat pointer would dangle once this function returns; "
            "allocate on the heap ('new {}') and return the pointer",
            SpellType(*Compiler(ctx), structType), SpellType(*Compiler(ctx), interfaceType),
            SpellType(*Compiler(ctx), structType)));
    }

/*
 * The values a scalar pointer slot (a pointer local or a parameter's own slot) may hold just
 * before `before` (the end of `atBlock` when null): the nearest store into the slot on each
 * backward path. False when
 * the slot's address escapes (any use other than a direct load, a store into it or a lifetime /
 * debug intrinsic) - a call could then write it - or when the walk grows past its bound.
 */
bool MainListener::ReachingPointerSlotStores(llvm::AllocaInst* slot, llvm::BasicBlock* atBlock,
        llvm::Instruction* before, std::vector<llvm::Value*>& stored, bool* crossesBackEdge,
        std::vector<llvm::Value*>* backEdgeOnly)
{
        if (slot == nullptr || atBlock == nullptr || !slot->getAllocatedType()->isPointerTy()
            || slot->isArrayAllocation())
            return false;
        if (crossesBackEdge != nullptr) *crossesBackEdge = false;
        if (backEdgeOnly != nullptr) backEdgeOnly->clear();
        // Built only for a caller that asks about back edges (the dominance test is the back-edge test).
        std::unique_ptr<llvm::DominatorTree> dom;
        if (crossesBackEdge != nullptr || backEdgeOnly != nullptr)
            dom = std::make_unique<llvm::DominatorTree>(*atBlock->getParent());
        for (llvm::User* user : slot->users())
        {
            if (auto* reload = llvm::dyn_cast<llvm::LoadInst>(user); reload != nullptr && reload->getType()->isPointerTy())
                continue;
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                store != nullptr && store->getPointerOperand() == slot && store->getValueOperand() != slot
                && store->getValueOperand()->getType()->isPointerTy())
                continue;
            if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                intrinsic != nullptr && (intrinsic->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)))
                continue;
            return false;
        }
        // Each work item carries whether its path took a loop back edge; `visited` is keyed by (block, crossed).
        // A store reached only over a back edge is the flag: a loop that never stores the slot adds no flag.
        struct Step { llvm::BasicBlock* block; llvm::Instruction* from; bool crossed; };
        std::unordered_set<llvm::BasicBlock*> visited[2];
        std::vector<Step> work{ { atBlock, before, false } };
        // Keyed by the store instruction: two stores of one value are two reaching definitions.
        std::unordered_set<llvm::StoreInst*> reachedUncrossed;
        std::vector<llvm::StoreInst*> reachedCrossed;
        std::vector<llvm::StoreInst*> reached;
        while (!work.empty())
        {
            auto [block, from, crossed] = work.back();
            work.pop_back();
            bool killed = false;
            for (auto it = from != nullptr ? from->getIterator() : block->end(); it != block->begin();)
            {
                --it;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it); store != nullptr && store->getPointerOperand() == slot)
                {
                    llvm::Value* value = store->getValueOperand();
                    stored.push_back(value);
                    reached.push_back(store);
                    if (crossed) reachedCrossed.push_back(store);
                    else reachedUncrossed.insert(store);
                    killed = true;
                    break;
                }
            }
            if (killed) continue;
            for (llvm::BasicBlock* pred : llvm::predecessors(block))
            {
                const bool next = crossed || (dom != nullptr && dom->dominates(block, pred));
                if (visited[next ? 1 : 0].insert(pred).second) work.push_back({ pred, nullptr, next });
            }
            if (stored.size() > 64 || visited[0].size() + visited[1].size() > 4096) return false;
        }
        if (crossesBackEdge != nullptr || backEdgeOnly != nullptr)
        {
            for (llvm::StoreInst* hit : reachedCrossed)
                if (reachedUncrossed.count(hit) == 0)
                {
                    if (crossesBackEdge != nullptr) *crossesBackEdge = true;
                    if (backEdgeOnly != nullptr) backEdgeOnly->push_back(hit->getValueOperand());
                }
            if (crossesBackEdge == nullptr) return true;
            // A loop around the use that stores the slot: a reaching store from outside it is a first-pass value.
            llvm::LoopInfo loops(*dom);
            for (llvm::Loop* loop = loops.getLoopFor(atBlock); loop != nullptr; loop = loop->getParentLoop())
            {
                bool storesSlot = false;
                for (llvm::BasicBlock* block : loop->blocks())
                    for (llvm::Instruction& inst : *block)
                        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst); store != nullptr && store->getPointerOperand() == slot)
                            storesSlot = true;
                if (!storesSlot) continue;
                for (llvm::StoreInst* hit : reached)
                    if (!loop->contains(hit->getParent())) *crossesBackEdge = true;
            }
        }
        return true;
    }

bool MainListener::ReachingFieldSlotStores(llvm::Value* address, llvm::BasicBlock* atBlock,
        llvm::Instruction* before, const llvm::DataLayout& layout, std::vector<llvm::Value*>& stored,
        std::vector<int64_t>* within)
{
        if (address == nullptr || atBlock == nullptr || !address->getType()->isPointerTy()) return false;
        int64_t offset = 0;
        auto* root = FieldAddressRoot(address, layout, offset);
        if (root == nullptr || (root == address && root->getAllocatedType()->isPointerTy())) return false;
        return ReachingFieldSlotStoresAt(root, offset, atBlock, before, layout, stored, 0, within);
    }

llvm::AllocaInst* MainListener::FieldAddressRoot(llvm::Value* address, const llvm::DataLayout& layout, int64_t& offset)
{
        llvm::APInt at(layout.getIndexTypeSizeInBits(address->getType()), 0);
        llvm::Value* base = address->stripAndAccumulateConstantOffsets(layout, at, true);
        offset = at.getSExtValue();
        if (auto* root = llvm::dyn_cast<llvm::AllocaInst>(base)) return root;
        // A field reached through `hp` whose every reaching value is `&h` is h's field.
        auto* load = llvm::dyn_cast<llvm::LoadInst>(base);
        auto* slot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
        std::vector<llvm::Value*> reaching;
        if (slot == nullptr || !ReachingPointerSlotStores(slot, load->getParent(), load, reaching) || reaching.empty())
            return nullptr;
        int64_t aliasAt = 0;
        auto* candidate = llvm::dyn_cast<llvm::AllocaInst>(llvm::getUnderlyingObject(reaching.front()));
        if (candidate == nullptr || AliasedRootOfLoad(load, candidate, layout, aliasAt) != 1) return nullptr;
        offset += aliasAt;
        return candidate;
    }

bool MainListener::IsAddressOnlyPointerSlot(llvm::AllocaInst* slot)
{
        if (slot == nullptr || !slot->getAllocatedType()->isPointerTy() || slot->isArrayAllocation()) return false;
        std::function<bool(llvm::Value*)> addressOnly = [&](llvm::Value* pointer) {
            for (llvm::User* user : pointer->users())
            {
                if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                    gep != nullptr && gep->getPointerOperand() == pointer && gep->hasAllConstantIndices())
                {
                    if (!addressOnly(gep)) return false;
                    continue;
                }
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load != nullptr && load->getPointerOperand() == pointer)
                    continue;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getPointerOperand() == pointer && store->getValueOperand() != pointer)
                    continue;
                if (llvm::isa<llvm::ICmpInst>(user)) continue;
                return false;
            }
            return true;
        };
        for (llvm::User* user : slot->users())
        {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
                load != nullptr && load->getPointerOperand() == slot && load->getType()->isPointerTy())
            {
                // A reassignment's release of the old value (EmitOwnedPtrRelease) keeps no alias.
                if (load->getMetadata("cflat.own-release-read") != nullptr) continue;
                if (!addressOnly(load)) return false;
                continue;
            }
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && store->getPointerOperand() == slot
                && store->getValueOperand() != slot && store->getValueOperand()->getType()->isPointerTy())
                continue;
            if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                intrinsic != nullptr && (intrinsic->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)))
                continue;
            return false;
        }
        return true;
    }

int MainListener::AliasedRootOfLoad(llvm::LoadInst* load, llvm::AllocaInst* root, const llvm::DataLayout& layout,
        int64_t& offset)
{
        auto* slot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
        if (slot == nullptr || slot == root || !slot->getAllocatedType()->isPointerTy()) return 0;
        bool holdsRoot = false;
        for (llvm::User* user : slot->users())
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && store->getPointerOperand() == slot
                && store->getValueOperand()->getType()->isPointerTy()
                && llvm::getUnderlyingObject(store->getValueOperand()) == root)
                holdsRoot = true;
        if (!holdsRoot) return 0;
        std::vector<llvm::Value*> reaching;
        if (!IsAddressOnlyPointerSlot(slot) || !ReachingPointerSlotStores(slot, load->getParent(), load, reaching))
            return -1;
        // Every reaching value must be the same place in `root` (or none of them in it); a mix is unknown.
        bool sawRoot = false, sawOther = false;
        int64_t rootAt = 0;
        for (llvm::Value* value : reaching)
        {
            llvm::APInt at(layout.getIndexTypeSizeInBits(value->getType()), 0);
            llvm::Value* base = value->stripAndAccumulateConstantOffsets(layout, at, true);
            if (base == root)
            {
                if (sawRoot && rootAt != at.getSExtValue()) return -1;
                sawRoot = true;
                rootAt = at.getSExtValue();
                continue;
            }
            if (llvm::getUnderlyingObject(value) == root) return -1;
            if (llvm::isa<llvm::GlobalValue>(base) || llvm::isa<llvm::AllocaInst>(base)
                || llvm::isa<llvm::Argument>(base) || llvm::isa<llvm::ConstantPointerNull>(base))
            {
                sawOther = true;
                continue;
            }
            return -1;
        }
        if (!sawRoot) return 0;
        offset = rootAt;
        return sawOther ? 2 : 1;
    }

bool MainListener::ReachingFieldSlotStoresAt(llvm::AllocaInst* root, int64_t field, llvm::BasicBlock* atBlock,
        llvm::Instruction* before, const llvm::DataLayout& layout, std::vector<llvm::Value*>& stored, int depth,
        std::vector<int64_t>* within)
{
        auto record = [&](llvm::Value* value, int64_t inside) {
            stored.push_back(value);
            if (within != nullptr) within->push_back(inside);
        };
        if (root == nullptr || atBlock == nullptr || root->isArrayAllocation()) return false;
        const int64_t fieldSize = (int64_t)layout.getPointerSize();
        auto derivesFromRoot = [&](llvm::Value* v) {
            return v != nullptr && v->getType()->isPointerTy() && llvm::getUnderlyingObject(v) == root;
        };
        // `H* hp = &h;` binds an alias, not an escape, when hp is only ever read or written through.
        auto bindsAlias = [&](llvm::StoreInst* store) {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
            return slot != nullptr && slot != root && IsAddressOnlyPointerSlot(slot);
        };
        std::unordered_set<llvm::BasicBlock*> visited;
        std::vector<std::pair<llvm::BasicBlock*, llvm::Instruction*>> work{ { atBlock, before } };
        while (!work.empty())
        {
            auto [block, from] = work.back();
            work.pop_back();
            bool killed = false;
            for (auto it = from != nullptr ? from->getIterator() : block->end(); it != block->begin();)
            {
                --it;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it))
                {
                    // The struct's address saved anywhere could be written through later: unknown.
                    if (derivesFromRoot(store->getValueOperand()) && !bindsAlias(store)) return false;
                    llvm::APInt offset(layout.getIndexTypeSizeInBits(store->getPointerOperand()->getType()), 0);
                    llvm::Value* base = store->getPointerOperand()->stripAndAccumulateConstantOffsets(
                        layout, offset, true);
                    int64_t at = offset.getSExtValue();
                    bool weakUpdate = false;
                    if (base != root)
                    {
                        if (derivesFromRoot(store->getPointerOperand())) return false;
                        // A store through `hp` whose every reaching value is `&h` is a store into h.
                        int64_t aliasAt = 0;
                        const int aliased = AliasedRootOfLoad(llvm::dyn_cast<llvm::LoadInst>(base), root, layout, aliasAt);
                        if (aliased < 0) return false;
                        if (aliased == 0) continue;
                        at += aliasAt;
                        weakUpdate = aliased == 2;
                    }
                    llvm::Value* value = store->getValueOperand();
                    const int64_t size = (int64_t)layout.getTypeStoreSize(value->getType()).getFixedValue();
                    if (at + size <= field || field + fieldSize <= at) continue;
                    const bool exact = at == field && value->getType()->isPointerTy();
                    // `hp` holds `&h` on some paths only: a weak update, the field may hold this value or
                    // what it held before, so the earlier stores stay reaching.
                    if (!weakUpdate) killed = true;
                    bool resolved = false;
                    // A whole-struct copy (`H h2 = h;`, `h2 = h;`): the field as the source local held it.
                    auto* copied = llvm::dyn_cast<llvm::LoadInst>(value);
                    if (!exact && copied != nullptr && value->getType()->isAggregateType() && at <= field
                        && field + fieldSize <= at + size && depth < 8)
                    {
                        int64_t sourceOffset = 0;
                        auto* source = FieldAddressRoot(copied->getPointerOperand(), layout, sourceOffset);
                        std::vector<llvm::Value*> inner;
                        std::vector<int64_t> innerWithin;
                        if (source != nullptr && ReachingFieldSlotStoresAt(source, sourceOffset + field - at,
                                copied->getParent(), copied, layout, inner, depth + 1, &innerWithin))
                        {
                            for (size_t i = 0; i < inner.size(); ++i) record(inner[i], innerWithin[i]);
                            resolved = true;
                        }
                    }
                    // A struct built by a call (`H h2 = idH(h);`), read off one (`idA(a).e[1]`) or a by-value
                    // parameter's copy: the aggregate itself, resolved by the reader (FrameRootOfView).
                    const bool wholeAggregate = !exact && value->getType()->isAggregateType() && at <= field
                        && field + fieldSize <= at + size
                        && (llvm::isa<llvm::CallBase>(value) || llvm::isa<llvm::Argument>(value)
                            || llvm::isa<llvm::ExtractValueInst>(value));
                    if (!resolved) record(exact || wholeAggregate ? value : nullptr, wholeAggregate ? field - at : -1);
                    if (weakUpdate) continue;
                    break;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&*it))
                {
                    if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
                        intrinsic != nullptr && (intrinsic->isLifetimeStartOrEnd()
                            || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)))
                        continue;
                    // The hidden result slot: operand 0, or 1 behind a method / interface receiver.
                    unsigned sretIndex = 0;
                    SretCallResultType(call, sretIndex);
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                        if (i != sretIndex && derivesFromRoot(call->getArgOperand(i))) return false;
                    // An in-place ctor building (part of) root reads like a store of a by-value
                    // ctor result: the whole aggregate, resolved by the reader (FrameRootOfView).
                    // Direct or indirect (function pointer, interface dispatch) alike.
                    const llvm::Value* slot = call->arg_size() > sretIndex && call->getType()->isVoidTy()
                            && call->paramHasAttr(sretIndex, llvm::Attribute::StructRet)
                        ? call->getArgOperand(sretIndex) : nullptr;
                    if (call->arg_size() == 0 || !derivesFromRoot(call->getArgOperand(sretIndex))) continue;
                    if (slot == nullptr) return false;
                    llvm::APInt offset(layout.getIndexTypeSizeInBits(slot->getType()), 0);
                    if (slot->stripAndAccumulateConstantOffsets(layout, offset, true) != root) return false;
                    const int64_t at = offset.getSExtValue();
                    llvm::Type* built = call->getParamStructRetType(sretIndex);
                    const int64_t size = built != nullptr && built->isSized()
                        ? (int64_t)layout.getTypeStoreSize(built).getFixedValue() : 0;
                    if (size == 0) return false;
                    if (at + size <= field || field + fieldSize <= at) continue;
                    const bool covers = at <= field && field + fieldSize <= at + size;
                    record(covers ? call : nullptr, covers ? field - at : -1);
                    killed = true;
                    break;
                }
            }
            if (killed) continue;
            for (llvm::BasicBlock* pred : llvm::predecessors(block))
                if (visited.insert(pred).second) work.emplace_back(pred, nullptr);
            if (stored.size() > 64 || visited.size() > 4096) return false;
        }
        return true;
    }

MainListener::FrameViewRoot MainListener::FrameRootOfView(llvm::Value* value, llvm::Value* unloadedSlot,
        int64_t within)
{
        auto* compiler = compilerLLVM;
        FrameViewRoot found;
        llvm::BasicBlock* here = compiler->builder->GetInsertBlock();
        if (here == nullptr) return found;
        llvm::Function* fn = here->getParent();
        const llvm::DataLayout& layout = compiler->module->getDataLayout();
        std::unordered_set<llvm::Value*> visited;
        std::string via;
        auto slotName = [&](llvm::Value* address) {
            llvm::Value* root = llvm::getUnderlyingObject(address);
            return compiler->FindVariableNameByStorage(root);
        };
        std::function<void(llvm::Value*)> walk;
        std::function<void(llvm::Value*, int64_t)> walkAggregate;
        std::set<std::pair<llvm::Value*, int64_t>> visitedFields;
        auto walkAt = [&](llvm::Value* reaching, int64_t inside) {
            if (inside < 0) walk(reaching);
            else walkAggregate(reaching, inside);
        };
        auto walkSlot = [&](llvm::Value* address, llvm::BasicBlock* block, llvm::Instruction* before) {
            std::vector<llvm::Value*> stored;
            std::vector<int64_t> within;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address);
            if (slot != nullptr && !slot->getAllocatedType()->isPointerTy()) slot = nullptr;
            const bool known = slot != nullptr
                ? ReachingPointerSlotStores(slot, block, before, stored)
                : ReachingFieldSlotStores(address, block, before, layout, stored, &within);
            if (!known) return;
            const std::string name = slotName(address);
            llvm::SaveAndRestore<std::string> keep(via, via.empty() ? name : via);
            for (size_t i = 0; i < stored.size(); ++i)
            {
                walkAt(stored[i], i < within.size() ? within[i] : -1);
                if (found.Root != nullptr) return;
            }
        };
        // The pointer at offset `inside` of a struct value: the field a local's reaching stores left
        // there, or what a by-value call result maps it to (`idH(h).v` is h.v, `mkH(m).v` is m).
        walkAggregate = [&](llvm::Value* aggregate, int64_t inside) {
            if (found.Root != nullptr || aggregate == nullptr || !visitedFields.insert({ aggregate, inside }).second)
                return;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(aggregate))
            {
                int64_t offset = 0;
                llvm::AllocaInst* root = FieldAddressRoot(load->getPointerOperand(), layout, offset);
                std::vector<llvm::Value*> stored;
                std::vector<int64_t> within;
                if (root == nullptr || root->getAllocatedType()->isPointerTy()
                    || !ReachingFieldSlotStoresAt(root, offset + inside, load->getParent(), load, layout, stored, 0,
                           &within))
                    return;
                for (size_t i = 0; i < stored.size() && found.Root == nullptr; ++i) walkAt(stored[i], within[i]);
                return;
            }
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(aggregate))
            {
                // The fields of the local struct `pointer` points into, as they stand at the call.
                auto walkPointee = [&](llvm::Value* pointer, const std::vector<int64_t>* only) {
                    int64_t at = 0;
                    llvm::AllocaInst* pointee = FieldAddressRoot(pointer, layout, at);
                    std::vector<int64_t> leaves;
                    if (only != nullptr) for (int64_t leaf : *only) leaves.push_back(at + leaf);
                    if (pointee == nullptr || !pointee->getAllocatedType()->isStructTy()
                        || (only == nullptr && !PointerLeafOffsets(pointee->getAllocatedType(), layout, 0, leaves)))
                        return false;
                    for (int64_t leaf : leaves)
                    {
                        std::vector<llvm::Value*> stored;
                        std::vector<int64_t> within;
                        if (!ReachingFieldSlotStoresAt(pointee, leaf, call->getParent(), call, layout, stored, 0, &within))
                            continue;
                        for (size_t i = 0; i < stored.size() && found.Root == nullptr; ++i) walkAt(stored[i], within[i]);
                    }
                    return true;
                };
                std::vector<std::pair<unsigned, int64_t>> sources;
                if (StructReturnFieldSources(call, inside, sources))
                {
                    for (const auto& [index, at] : sources)
                    {
                        if (index >= call->arg_size() || found.Root != nullptr) continue;
                        llvm::Value* argument = call->getArgOperand(index);
                        // `x.v` read through a pointer parameter: that field of what the argument points at.
                        const std::vector<int64_t> field{ at };
                        if (argument->getType()->isPointerTy() && at >= 0)
                        {
                            if (!walkPointee(argument, &field)) walk(argument);
                        }
                        else
                            walkAt(argument, at);
                    }
                    return;
                }
                // Unresolved (body not visible, indirect, an opaque write in it): it may move any field to
                // any other, so every pointer argument and every field of each struct argument.
                for (llvm::Value* argument : call->args())
                {
                    if (found.Root != nullptr) return;
                    if (argument->getType()->isPointerTy())
                    {
                        if (!walkPointee(argument, nullptr)) walk(argument);
                    }
                    else if (argument->getType()->isAggregateType())
                        walk(argument);
                }
                return;
            }
            if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(aggregate))
            {
                const int64_t at = AggregateIndexOffset(extract->getAggregateOperand()->getType(),
                    extract->getIndices(), layout);
                if (at >= 0) walkAggregate(extract->getAggregateOperand(), at + inside);
                return;
            }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(aggregate))
            {
                for (llvm::Value* incoming : phi->incoming_values()) walkAggregate(incoming, inside);
                return;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(aggregate))
            {
                walkAggregate(select->getTrueValue(), inside);
                walkAggregate(select->getFalseValue(), inside);
            }
        };
        walk = [&](llvm::Value* current) {
            if (found.Root != nullptr || current == nullptr) return;
            // A whole struct value with no field named: each of its pointer fields.
            if (current->getType()->isAggregateType())
            {
                std::vector<int64_t> leaves;
                if (!PointerLeafOffsets(current->getType(), layout, 0, leaves)) return;
                for (int64_t leaf : leaves) walkAggregate(current, leaf);
                return;
            }
            // A field read straight off a struct value (`return idH(h).v;`).
            if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(current))
            {
                const int64_t at = AggregateIndexOffset(extract->getAggregateOperand()->getType(),
                    extract->getIndices(), layout);
                if (at >= 0) walkAggregate(extract->getAggregateOperand(), at);
                return;
            }
            if (!current->getType()->isPointerTy()) return;
            current = current->stripPointerCasts();
            if (!visited.insert(current).second) return;
            if (llvm::isa<llvm::AllocaInst>(current))
            {
                found = { current, via };
                return;
            }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                for (llvm::Value* incoming : phi->incoming_values()) walk(incoming);
                return;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                walk(select->getTrueValue());
                walk(select->getFalseValue());
                return;
            }
            if (const auto* join = compiler->FindNullCoalesceJoin(current))
            {
                for (const auto& arm : join->Arms) walk(arm.Value);
                return;
            }
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
            {
                walk(gep->getPointerOperand());
                return;
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
            {
                walkSlot(load->getPointerOperand(), load->getParent(), load);
                return;
            }
            // A call handing back a borrow of a frame-rooted argument (`idv(m)`), as at a return.
            auto* call = llvm::dyn_cast<llvm::CallBase>(current);
            if (call == nullptr) return;
            bool borrowedResult = compiler->IsAliasValue(call);
            if (!borrowedResult && call->getCalledFunction() != nullptr)
            {
                std::vector<std::pair<unsigned, unsigned>> borrowedArguments;
                borrowedResult = compiler->ReturnBorrowedArguments(call->getCalledFunction(), borrowedArguments);
            }
            bool statementOwnedTempRoot = false;
            const int borrowKind = CallResultFrameBorrowKind(call, compiler, fn, nullptr, &statementOwnedTempRoot);
            // Kind 2 only (frame storage): a local OWNER's view getter may hand out heap storage
            // that outlives it (test_move t472_view_getter_value_after_scope).
            if (!statementOwnedTempRoot && !(borrowedResult && borrowKind == 2)) return;
            if (!statementOwnedTempRoot && CallResultProvenNonFrame(call)) return;
            // Name the local the borrowed argument roots at, through the call that relays it.
            const auto* symbol = call->getCalledFunction() != nullptr
                ? compiler->FindSymbolForFunction(call->getCalledFunction()) : nullptr;
            const std::string callee = symbol != nullptr ? symbol->SourceName : std::string();
            for (llvm::Value* argument : call->args())
            {
                llvm::SaveAndRestore<std::string> keep(via, via.empty() ? callee : via);
                walk(argument);
                if (found.Root != nullptr) return;
            }
            found = { current, via.empty() ? callee : via };
        };
        if (value != nullptr) walkAt(value, value->getType()->isAggregateType() ? within : -1);
        else if (unloadedSlot != nullptr) walkSlot(unloadedSlot, here, nullptr);
        return found;
    }

bool MainListener::HoldsNothingItFrees(LLVMBackend* compiler, llvm::Type* type, int depth)
{
        if (type == nullptr || depth > 8) return false;
        if (auto* arrayType = llvm::dyn_cast<llvm::ArrayType>(type))
            return HoldsNothingItFrees(compiler, arrayType->getElementType(), depth + 1);
        auto* structType = llvm::dyn_cast<llvm::StructType>(type);
        if (structType == nullptr) return !type->isPointerTy();
        for (const auto& [name, data] : compiler->dataStructures)
            if (data.StructType == structType)
                return data.Destructor == nullptr && !compiler->IsCxxRecord(name)
                    && !compiler->TypeHasDestructor(name);
        return false;
    }

bool MainListener::PointerLeafOffsets(llvm::Type* type, const llvm::DataLayout& layout, int64_t base,
        std::vector<int64_t>& offsets, int depth)
{
        if (type == nullptr || depth > 8 || offsets.size() > 64) return false;
        // An opaque type, or one holding it, has no layout to read.
        if ((type->isStructTy() || type->isArrayTy()) && !type->isSized()) return false;
        if (type->isPointerTy())
        {
            offsets.push_back(base);
            return true;
        }
        if (auto* structType = llvm::dyn_cast<llvm::StructType>(type))
        {
            if (structType->isOpaque()) return false;
            const llvm::StructLayout* structLayout = layout.getStructLayout(structType);
            for (unsigned i = 0; i < structType->getNumElements(); ++i)
                if (!PointerLeafOffsets(structType->getElementType(i), layout,
                        base + (int64_t)structLayout->getElementOffset(i), offsets, depth + 1))
                    return false;
            return true;
        }
        if (auto* arrayType = llvm::dyn_cast<llvm::ArrayType>(type))
        {
            llvm::Type* element = arrayType->getElementType();
            if (element->isIntegerTy() || element->isFloatingPointTy()) return true;
            if (arrayType->getNumElements() > 64) return false;
            const int64_t stride = (int64_t)layout.getTypeAllocSize(element);
            for (uint64_t k = 0; k < arrayType->getNumElements(); ++k)
                if (!PointerLeafOffsets(element, layout, base + (int64_t)k * stride, offsets, depth + 1)) return false;
            return true;
        }
        return !type->getScalarType()->isPointerTy();
    }

int64_t MainListener::AggregateIndexOffset(llvm::Type* type, llvm::ArrayRef<unsigned> indices,
        const llvm::DataLayout& layout)
{
        int64_t offset = 0;
        for (unsigned index : indices)
        {
            if (auto* structType = llvm::dyn_cast<llvm::StructType>(type))
            {
                if (structType->isOpaque() || index >= structType->getNumElements()) return -1;
                offset += (int64_t)layout.getStructLayout(structType)->getElementOffset(index);
                type = structType->getElementType(index);
            }
            else if (auto* arrayType = llvm::dyn_cast<llvm::ArrayType>(type))
            {
                offset += (int64_t)index * (int64_t)layout.getTypeAllocSize(arrayType->getElementType());
                type = arrayType->getElementType();
            }
            else
                return -1;
        }
        return offset;
    }

bool MainListener::StructReturnFieldSources(llvm::CallBase* call, int64_t resultOffset,
        std::vector<std::pair<unsigned, int64_t>>& sources, int depth)
{
        /*
         * Where the pointer at `resultOffset` of a struct returned by value may come from: an argument
         * itself (offset -1, `r.v = x;`) or a field of a by-value struct argument (`return x;` maps F
         * to F). False when some flow is not resolved; the proven ones are listed even then.
         */
        auto* compiler = compilerLLVM;
        llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        const auto* symbol = callee != nullptr ? compiler->FindSymbolForFunction(callee) : nullptr;
        unsigned sretIndex = 0;
        const bool sretCallee = call != nullptr && !call->getType()->isAggregateType()
            && SretCallResultType(call, sretIndex) != nullptr;
        if (symbol == nullptr || symbol->IsCxx || callee->isDeclaration() || callee == compiler->currentFunction
            || (!callee->getReturnType()->isAggregateType() && !sretCallee) || depth > 4)
            return false;
        for (const auto& block : *callee)
            if (cflat_llvm::GetTerminatorOrNull(&block) == nullptr) return false;
        const llvm::DataLayout& layout = compiler->module->getDataLayout();
        bool complete = true;
        std::set<std::pair<llvm::Value*, int64_t>> seen;
        std::function<void(llvm::Value*, int64_t, int)> visit;
        auto visitReaching = [&](llvm::AllocaInst* root, int64_t at, llvm::LoadInst* load, int steps) {
            std::vector<llvm::Value*> stored;
            std::vector<int64_t> within;
            if (!ReachingFieldSlotStoresAt(root, at, load->getParent(), load, layout, stored, 0, &within))
            {
                complete = false;
                return;
            }
            for (size_t i = 0; i < stored.size(); ++i) visit(stored[i], within[i], steps + 1);
        };
        // `inside` -1: `value` is the pointer itself; else the pointer at that offset of aggregate `value`.
        visit = [&](llvm::Value* value, int64_t inside, int steps) {
            if (value == nullptr || steps > 16)
            {
                complete = false;
                return;
            }
            if (inside < 0) value = value->stripPointerCasts();
            if (!seen.insert({ value, inside }).second) return;
            if (llvm::isa<llvm::Constant>(value)) return;
            if (auto* argument = llvm::dyn_cast<llvm::Argument>(value))
            {
                sources.emplace_back(argument->getArgNo(), inside);
                return;
            }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            {
                for (llvm::Value* incoming : phi->incoming_values()) visit(incoming, inside, steps + 1);
                return;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            {
                visit(select->getTrueValue(), inside, steps + 1);
                visit(select->getFalseValue(), inside, steps + 1);
                return;
            }
            if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value))
            {
                const int64_t at = AggregateIndexOffset(extract->getAggregateOperand()->getType(),
                    extract->getIndices(), layout);
                if (at < 0) complete = false;
                else visit(extract->getAggregateOperand(), at + std::max<int64_t>(inside, 0), steps + 1);
                return;
            }
            if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value); insert != nullptr && inside >= 0)
            {
                const int64_t at = AggregateIndexOffset(insert->getType(), insert->getIndices(), layout);
                const int64_t size = (int64_t)layout.getTypeStoreSize(insert->getInsertedValueOperand()->getType());
                if (at < 0) complete = false;
                else if (inside < at || inside >= at + size) visit(insert->getAggregateOperand(), inside, steps + 1);
                else visit(insert->getInsertedValueOperand(),
                    insert->getInsertedValueOperand()->getType()->isPointerTy() ? -1 : inside - at, steps + 1);
                return;
            }
            if (inside < 0)
            {
                if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                {
                    visit(gep->getPointerOperand(), -1, steps + 1);
                    return;
                }
            }
            if (auto* inner = llvm::dyn_cast<llvm::CallBase>(value);
                inner != nullptr && inside >= 0 && inner->getType()->isAggregateType())
            {
                std::vector<std::pair<unsigned, int64_t>> nested;
                if (!StructReturnFieldSources(inner, inside, nested, depth + 1)) complete = false;
                for (const auto& [index, at] : nested)
                    if (index < inner->arg_size()) visit(inner->getArgOperand(index), at, steps + 1);
                return;
            }
            // A pointer call hands back only the arguments its borrow summary lists; one given no
            // pointer or struct (`new int[3]`) hands back none.
            if (auto* inner = llvm::dyn_cast<llvm::CallBase>(value); inner != nullptr && inside < 0)
            {
                if (std::none_of(inner->arg_begin(), inner->arg_end(), [](const llvm::Use& use) {
                        return use->getType()->isPointerTy() || use->getType()->isAggregateType();
                    }))
                    return;
                std::vector<std::pair<unsigned, unsigned>> borrowed;
                bool pending = false;
                if (inner->getCalledFunction() == nullptr
                    || !compiler->ReturnBorrowedArguments(inner->getCalledFunction(), borrowed, &pending) || pending)
                {
                    complete = false;
                    return;
                }
                for (const auto& [index, level] : borrowed)
                {
                    if (level != 0 || index >= inner->arg_size()) complete = false;
                    else visit(inner->getArgOperand(index), -1, steps + 1);
                }
                return;
            }
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            if (load == nullptr)
            {
                complete = false;
                return;
            }
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()->stripPointerCasts());
            if (inside < 0 && slot != nullptr && slot->getAllocatedType()->isPointerTy())
            {
                std::vector<llvm::Value*> stored;
                if (!ReachingPointerSlotStores(slot, load->getParent(), load, stored)) complete = false;
                else for (llvm::Value* reaching : stored) visit(reaching, -1, steps + 1);
                return;
            }
            int64_t offset = 0;
            llvm::AllocaInst* root = FieldAddressRoot(load->getPointerOperand(), layout, offset);
            if (root == nullptr)
            {
                // `x.v` through a pointer parameter the callee only reads: that field of the argument's pointee.
                llvm::APInt at(layout.getIndexTypeSizeInBits(load->getPointerOperand()->getType()), 0);
                llvm::Value* base = load->getPointerOperand()->stripAndAccumulateConstantOffsets(layout, at, true);
                if (llvm::Argument* parameter = ReadOnlyPointerParameter(base))
                {
                    sources.emplace_back(parameter->getArgNo(), at.getSExtValue() + std::max<int64_t>(inside, 0));
                    return;
                }
            }
            if (root == nullptr || root->getAllocatedType()->isPointerTy())
            {
                complete = false;
                return;
            }
            visitReaching(root, offset + std::max<int64_t>(inside, 0), load, steps);
        };
        for (auto& block : *callee)
            if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                ret != nullptr && ret->getReturnValue() != nullptr)
                visit(ret->getReturnValue(), resultOffset, 0);
            else if (ret != nullptr && sretCallee)
            {
                // A hidden result slot return: the aggregate the by-value return stored into it.
                llvm::Value* returned = nullptr;
                for (auto it = ret->getReverseIterator(); it != block.rend() && returned == nullptr; ++it)
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it);
                        store != nullptr && store->getValueOperand()->getType()->isAggregateType()
                        && store->getPointerOperand() == callee->getArg(sretIndex))
                        returned = store->getValueOperand();
                if (returned == nullptr) complete = false;
                else visit(returned, resultOffset, 0);
            }
        return complete;
    }

llvm::Argument* MainListener::ReadOnlyPointerParameter(llvm::Value* base)
{
        /*
         * The pointer parameter `base` holds: the parameter itself, or a load of the one local it was
         * spilled to. Only when nothing in the callee writes through it, passes it on or re-points the
         * local, so the pointee's fields stand as the caller left them.
         */
        llvm::Argument* parameter = llvm::dyn_cast_or_null<llvm::Argument>(base);
        llvm::AllocaInst* spill = nullptr;
        if (parameter == nullptr)
        {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(base);
            spill = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
            if (spill == nullptr || !spill->getAllocatedType()->isPointerTy()) return nullptr;
            for (llvm::User* user : spill->users())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr
                    && store->getPointerOperand() == spill)
                {
                    if (parameter != nullptr || !llvm::isa<llvm::Argument>(store->getValueOperand())) return nullptr;
                    parameter = llvm::cast<llvm::Argument>(store->getValueOperand());
                }
        }
        if (parameter == nullptr || !parameter->getType()->isPointerTy()) return nullptr;
        std::function<bool(llvm::Value*, int)> readOnly = [&](llvm::Value* pointer, int depth) {
            if (depth > 8) return false;
            for (llvm::User* user : pointer->users())
            {
                if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user); gep != nullptr
                    && gep->getPointerOperand() == pointer)
                {
                    if (!readOnly(gep, depth + 1)) return false;
                    continue;
                }
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load != nullptr && load->getPointerOperand() == pointer)
                    continue;
                // The one spill of the parameter into its local; that local's reads are checked below.
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && pointer == parameter
                    && store->getValueOperand() == parameter && store->getPointerOperand() == spill)
                    continue;
                if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                    intrinsic != nullptr && llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic))
                    continue;
                return false;
            }
            return true;
        };
        if (!readOnly(parameter, 0)) return nullptr;
        if (spill != nullptr)
            for (llvm::User* user : spill->users())
            {
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                {
                    if (!readOnly(load, 0)) return nullptr;
                    continue;
                }
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && store->getPointerOperand() == spill
                    && store->getValueOperand() == parameter)
                    continue;
                if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                    intrinsic != nullptr && (intrinsic->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)))
                    continue;
                return nullptr;
            }
        return parameter;
    }

bool MainListener::StructReturnMayReturnArguments(llvm::CallBase* call, std::vector<unsigned>& arguments)
{
        arguments.clear();
        const llvm::DataLayout& layout = compilerLLVM->module->getDataLayout();
        std::vector<int64_t> leaves;
        unsigned sretIndex = 0;
        llvm::Type* resultType = call == nullptr ? nullptr
            : call->getType()->isAggregateType() ? call->getType() : SretCallResultType(call, sretIndex);
        if (resultType == nullptr || !PointerLeafOffsets(resultType, layout, 0, leaves))
            return false;
        std::set<unsigned> found;
        bool complete = true;
        for (int64_t leaf : leaves)
        {
            std::vector<std::pair<unsigned, int64_t>> sources;
            if (!StructReturnFieldSources(call, leaf, sources)) complete = false;
            for (const auto& source : sources) found.insert(source.first);
        }
        arguments.assign(found.begin(), found.end());
        return complete;
    }

bool MainListener::ValueProvenNonFrame(llvm::Value* value, int depth)
{
        if (value == nullptr || depth > 8) return false;
        value = value->stripPointerCasts();
        // A constant (null, a global, a function) or a parameter: caller or program storage; a
        // by-value struct parameter arrives as an aggregate, its fields are the caller's values.
        if (llvm::isa<llvm::Constant>(value)) return true;
        if (llvm::isa<llvm::Argument>(value))
            return !value->getType()->isAggregateType() || HoldsNothingItFrees(compilerLLVM, value->getType());
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (llvm::Value* incoming : phi->incoming_values())
                if (!ValueProvenNonFrame(incoming, depth + 1)) return false;
            return true;
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return ValueProvenNonFrame(select->getTrueValue(), depth + 1)
                && ValueProvenNonFrame(select->getFalseValue(), depth + 1);
        if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
            return ValueProvenNonFrame(gep->getPointerOperand(), depth + 1);
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            return PointeeProvenNonFrame(load->getPointerOperand(), load, depth + 1);
        // A struct returned by value may hold blocks its new holder owns: see PointeeProvenNonFrame.
        auto* call = llvm::dyn_cast<llvm::CallBase>(value);
        return call != nullptr && call->getType()->isPointerTy() && CallResultProvenNonFrame(call, depth + 1);
    }

bool MainListener::PointeeProvenNonFrame(llvm::Value* address, llvm::Instruction* at, int depth,
        bool receiverDisarmed)
{
        auto* compiler = compilerLLVM;
        if (address == nullptr || at == nullptr || depth > 8 || !address->getType()->isPointerTy()) return false;
        const llvm::DataLayout& layout = compiler->module->getDataLayout();
        int64_t offset = 0;
        if (llvm::AllocaInst* root = FieldAddressRoot(address, layout, offset))
        {
            std::vector<llvm::Value*> stored;
            if (root->getAllocatedType()->isPointerTy())
            {
                // A pointer or view local: what its reaching stores left there. An owning local
                // (`int[] n = new int[3];`) frees that block at scope exit, so `new` never proves.
                if (offset != 0 || !ReachingPointerSlotStores(root, at->getParent(), at, stored) || stored.empty())
                    return false;
                for (llvm::Value* reaching : stored)
                    if (!ValueProvenNonFrame(reaching, depth + 1)) return false;
                return true;
            }
            // A local struct or array: a read at a fixed type reaches only those leaves; a callee
            // reading through the address may reach any of them.
            auto* load = llvm::dyn_cast<llvm::LoadInst>(at);
            const bool exactRead = load != nullptr && load->getPointerOperand() == address;
            std::vector<int64_t> leaves;
            if (!PointerLeafOffsets(exactRead ? load->getType() : root->getAllocatedType(), layout,
                    exactRead ? offset : 0, leaves))
                return false;
            // An owner (`unique<T>`, a struct with a destructor) frees what it holds at scope exit.
            if (!HoldsNothingItFrees(compiler, root->getAllocatedType())) return false;
            const bool keepsFreshBlocks = receiverDisarmed;
            for (int64_t leaf : leaves)
            {
                stored.clear();
                if (!ReachingFieldSlotStoresAt(root, leaf, at->getParent(), at, layout, stored) || stored.empty())
                    return false;
                for (llvm::Value* reaching : stored)
                {
                    // A call handed no frame address (`new int[3]`) cannot return one; the disarm keeps
                    // whatever block it made alive past this frame.
                    auto* made = keepsFreshBlocks ? llvm::dyn_cast<llvm::CallBase>(reaching) : nullptr;
                    if (made != nullptr && made->getType()->isPointerTy()
                        && std::none_of(made->arg_begin(), made->arg_end(), [](const llvm::Use& use) {
                               return use->getType()->isPointerTy() || use->getType()->isAggregateType();
                           }))
                        continue;
                    // A plain struct returned by value: every argument it may copy is non-frame.
                    std::vector<unsigned> carried;
                    if (made != nullptr && made->getType()->isAggregateType()
                        && HoldsNothingItFrees(compiler, made->getType())
                        && StructReturnMayReturnArguments(made, carried)
                        && std::all_of(carried.begin(), carried.end(), [&](unsigned index) {
                               if (index >= made->arg_size()) return false;
                               llvm::Value* argument = made->getArgOperand(index);
                               return argument->getType()->isPointerTy()
                                   ? ValueProvenNonFrame(argument, depth + 1)
                                       && PointeeProvenNonFrame(argument, made, depth + 1)
                                   : ValueProvenNonFrame(argument, depth + 1);
                           }))
                        continue;
                    if (!ValueProvenNonFrame(reaching, depth + 1)) return false;
                }
            }
            return true;
        }
        // Memory of a global, behind a parameter, or behind a pointer proven not to be frame storage.
        llvm::Value* base = llvm::getUnderlyingObject(address->stripPointerCasts());
        if (llvm::isa<llvm::GlobalVariable>(base) || llvm::isa<llvm::Argument>(base)) return true;
        if (llvm::isa<llvm::LoadInst>(base)) return ValueProvenNonFrame(base, depth + 1);
        return false;
    }

bool MainListener::CallResultProvenNonFrame(llvm::CallBase* call, int depth)
{
        auto* compiler = compilerLLVM;
        if (call == nullptr || depth > 8) return false;
        llvm::Function* callee = call->getCalledFunction();
        const auto* symbol = callee != nullptr ? compiler->FindSymbolForFunction(callee) : nullptr;
        if (symbol == nullptr || symbol->IsCxx || compiler->CalleeReturnsOwned(callee)) return false;
        // A fresh allocation is owned by whoever holds it in this frame: never proven here.
        if (const auto* raw = compiler->FindRawArrayResult(call);
            raw != nullptr && (raw->Owns || raw->RuntimeOwns != nullptr))
            return false;
        if (compiler->IsOwnedNewTemp(call)) return false;
        std::vector<std::pair<unsigned, unsigned>> borrowed;
        bool pending = false;
        if (!compiler->ReturnBorrowedArguments(callee, borrowed, &pending) || pending) return false;
        // Borrowing no argument may mean a fresh block, owned by whichever local now holds it.
        if (borrowed.empty() && !symbol->ReturnsGlobalBorrow) return false;
        for (auto [index, levels] : borrowed)
        {
            if (index >= call->arg_size()) return false;
            llvm::Value* argument = call->getArgOperand(index);
            if (!argument->getType()->isPointerTy()) return false;
            // A CFlat method that may hand out its receiver's views disowns them before the call.
            const bool receiverDisarmed = index == 0 && symbol->IsMethod
                && (!compiler->IsReadOnlyMethod(*symbol) || compiler->ReceiverMayHandOutViewOrPointer(*symbol));
            if (levels == 0 ? !ValueProvenNonFrame(argument, depth + 1)
                    : levels != 1 || !PointeeProvenNonFrame(argument, call, depth + 1, receiverDisarmed))
                return false;
        }
        return true;
    }

bool MainListener::DestinationOutlivesFrame(const LLVMBackend::NamedVariable& destination) const
{
        if (IsProgramLifetimeStorage(destination)) return true;
        if (destination.Storage == nullptr || !destination.Storage->getType()->isPointerTy()) return false;
        // A global's address, a pointer read from a global, or a pointer local whose every reaching
        // store is one. A fresh `new` holder is NOT assumed to outlive the frame (needs lifetimes).
        std::unordered_set<llvm::Value*> visiting;
        std::function<bool(llvm::Value*)> pointeeOutlives = [&](llvm::Value* pointer) -> bool {
            if (pointer == nullptr) return false;
            pointer = pointer->stripPointerCasts();
            while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(pointer))
                pointer = gep->getPointerOperand()->stripPointerCasts();
            if (llvm::isa<llvm::GlobalVariable>(pointer)) return true;
            if (!visiting.insert(pointer).second) return false;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(pointer);
            if (load == nullptr || !load->getType()->isPointerTy()) return false;
            llvm::Value* slot = load->getPointerOperand()->stripPointerCasts();
            if (llvm::isa<llvm::GlobalVariable>(slot)) return true;
            std::vector<llvm::Value*> stored;
            if (!ReachingPointerSlotStores(llvm::dyn_cast<llvm::AllocaInst>(slot), load->getParent(), load, stored)
                || stored.empty())
                return false;
            return std::all_of(stored.begin(), stored.end(), pointeeOutlives);
        };
        llvm::Value* root = destination.Storage->stripPointerCasts();
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(root))
            root = gep->getPointerOperand()->stripPointerCasts();
        return pointeeOutlives(root);
    }

void MainListener::ReportFrameViewEscape(FrameViewRoot root, const LLVMBackend::NamedVariable& destination,
        const std::string& destinationName, antlr4::ParserRuleContext* ctx)
{
        std::string shownDestination = destinationName;
        if (shownDestination.empty() && destination.Storage != nullptr)
            for (const auto& [globalName, global] : compilerLLVM->globalNamedVariable)
                if (global == destination.Storage) { shownDestination = globalName; break; }
        if (shownDestination.empty()) shownDestination = "the destination";
        std::string local = llvm::isa<llvm::AllocaInst>(root.Root)
            ? compilerLLVM->FindVariableNameByStorage(root.Root) : std::string();
        std::string what;
        if (!local.empty())
            what = "a view of local '" + local + "'"
                + (!root.Via.empty() && root.Via != local ? " (through '" + root.Via + "')" : "");
        else if (!root.Via.empty())
            what = "a view of a local through '" + root.Via + "'";
        else
            what = "a view of a local";
        LogErrorContext(ctx, std::format("cannot store {} into '{}': it points into this function's own "
            "frame, and '{}' outlives it, so the view would dangle once the function returns. Store a view "
            "of global, static or heap storage instead, or copy the elements.", what, shownDestination,
            shownDestination));
    }

void MainListener::RejectFrameViewEscape(const LLVMBackend::NamedVariable& destination,
        const std::string& destinationName, const LLVMBackend::NamedVariable& source, llvm::Value* value,
        antlr4::ParserRuleContext* ctx)
{
        if (!DestinationOutlivesFrame(destination)) return;
        // `g = move v;` stays accepted: test_move moveviewTestGlobalFrameAssignment parks a frame view
        // in a global that way and moves it back out before its frame ends.
        if (source.IsExplicitMove || source.TypeAndValue.IsMove) return;
        llvm::Value* unloadedSlot = nullptr;
        if (value == nullptr && source.Storage != nullptr)
        {
            // A view local or field is read later; a fixed array (or a row of one) decays to its storage.
            if (source.TypeAndValue.Pointer || source.TypeAndValue.IsArrayView) unloadedSlot = source.Storage;
            else value = source.Storage;
        }
        FrameViewRoot root = FrameRootOfView(value, unloadedSlot);
        if (root.Root == nullptr) return;
        if (!source.FieldName.empty() && root.Via == source.CallerName)
            root.Via = !source.FieldPathText.get().empty() ? source.FieldPathText.get()
                                                     : source.CallerName + "." + source.FieldName;
        ReportFrameViewEscape(root, destination, destinationName, ctx);
    }

void MainListener::RejectFrameViewFieldEscape(const LLVMBackend::NamedVariable& destination,
        const std::string& destinationName, const LLVMBackend::NamedVariable& source,
        antlr4::ParserRuleContext* ctx)
{
        auto* compiler = compilerLLVM;
        if (source.IsExplicitMove || source.TypeAndValue.IsMove || source.TypeAndValue.Pointer
            || compiler->builder->GetInsertBlock() == nullptr)
            return;
        // The source struct's own storage: a whole local struct (or a struct field of one).
        llvm::Value* address = source.Storage;
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(source.Primary);
            load != nullptr && load->getType()->isStructTy())
            address = load->getPointerOperand();
        if (address == nullptr || !address->getType()->isPointerTy()) return;
        const llvm::DataLayout& layout = compiler->module->getDataLayout();
        llvm::APInt baseOffset(layout.getIndexTypeSizeInBits(address->getType()), 0);
        auto* root = llvm::dyn_cast<llvm::AllocaInst>(
            address->stripAndAccumulateConstantOffsets(layout, baseOffset, true));
        if (root == nullptr) return;
        // Every view field of a native struct, nested structs included; a layout that does not
        // map field-for-field onto its LLVM type (C++ lowering, unions) is skipped, not guessed.
        std::vector<std::pair<int64_t, std::string>> viewFields;
        std::function<void(const std::string&, int64_t, const std::string&, int)> collect;
        collect = [&](const std::string& typeName, int64_t offset, const std::string& path, int depth) {
            const std::string resolved = compiler->ResolveTypeAlias(typeName);
            auto data = compiler->dataStructures.find(resolved);
            if (depth > 8 || data == compiler->dataStructures.end() || compiler->IsCxxRecord(resolved)) return;
            auto* structType = llvm::dyn_cast_or_null<llvm::StructType>(
                compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = resolved }));
            const auto& fields = data->second.StructFields;
            if (structType == nullptr || structType->isOpaque() || !data->second.Bitfields.empty()
                || structType->getNumElements() != fields.size())
                return;
            const llvm::StructLayout* structLayout = layout.getStructLayout(structType);
            for (size_t i = 0; i < fields.size(); ++i)
            {
                const auto& field = fields[i];
                const int64_t at = offset + (int64_t)structLayout->getElementOffset((unsigned)i);
                const std::string fieldPath = path + "." + field.VariableName;
                auto* fixedArray = llvm::dyn_cast<llvm::ArrayType>(structType->getElementType((unsigned)i));
                if (field.IsArrayViewValue() && structType->getElementType((unsigned)i)->isPointerTy())
                    viewFields.emplace_back(at, fieldPath);
                else if (!field.Pointer && fixedArray != nullptr && fixedArray->getElementType()->isStructTy()
                    && fixedArray->getNumElements() <= 64)
                {
                    // A fixed array of structs: walk each element (`VH[2] hs` -> hs[0].v, hs[1].v).
                    const int64_t stride = (int64_t)layout.getTypeAllocSize(fixedArray->getElementType());
                    for (uint64_t k = 0; k < fixedArray->getNumElements(); ++k)
                        collect(field.TypeName, at + (int64_t)k * stride, std::format("{}[{}]", fieldPath, k),
                            depth + 1);
                }
                else if (!field.Pointer && field.ConstArraySize == 0 && !field.IsArrayView)
                    collect(field.TypeName, at, fieldPath, depth + 1);
            }
        };
        const std::string sourceName = !source.FieldPathText.get().empty() ? source.FieldPathText.get()
            : !source.FieldName.empty() ? source.CallerName + "." + source.FieldName
            : !source.CallerName.get().empty() ? source.CallerName.get() : compiler->FindVariableNameByStorage(root);
        collect(source.TypeAndValue.TypeName, baseOffset.getSExtValue(), sourceName, 0);
        if (viewFields.empty() || !DestinationOutlivesFrame(destination)) return;
        for (const auto& [offset, path] : viewFields)
        {
            std::vector<llvm::Value*> stored;
            std::vector<int64_t> within;
            if (!ReachingFieldSlotStoresAt(root, offset, compiler->builder->GetInsertBlock(), nullptr, layout, stored,
                    0, &within))
                continue;
            for (size_t i = 0; i < stored.size(); ++i)
            {
                FrameViewRoot found = FrameRootOfView(stored[i], nullptr, within[i]);
                if (found.Root == nullptr) continue;
                if (found.Via.empty()) found.Via = path;
                ReportFrameViewEscape(found, destination, destinationName, ctx);
                return;
            }
        }
    }

// True when `type` is a unique<T> wrapper struct.
static bool IsOwnerStructType(const LLVMBackend& compiler, const llvm::Type* type)
{
        auto* structType = llvm::dyn_cast<llvm::StructType>(type);
        return structType != nullptr && structType->hasName() && compiler.IsCoreUniqueType(structType->getName().str());
    }

/*
 * True when `address` lies in an owner that ends with this frame: a named local, a parameter the
 * callee owns, or an object one of those holds. A temporary copy is followed to what was stored in it.
 * `readsOwner` says the access names a unique<T> slot (its value is what the owner frees).
 */
bool MainListener::AddressIsInFrameOwner(llvm::Value* address, bool readsOwner,
                                         std::unordered_set<llvm::Value*>& visited)
{
        if (address == nullptr || !visited.insert(address).second) return false;
        auto* compiler = compilerLLVM;
        llvm::Value* base = address->stripPointerCasts();
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
        {
            readsOwner = readsOwner || IsOwnerStructType(*compiler, gep->getSourceElementType());
            base = gep->getPointerOperand()->stripPointerCasts();
        }
        if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(base))
        {
            if (const auto* binding = compiler->FindVariableByStorage(slot))
                return readsOwner && !binding->IsAliasBorrow && !binding->TypeAndValue.IsAlias
                    && !binding->IsRangeForBorrow && !IsBorrowedByValueParamBinding(compiler, *binding);
            for (llvm::User* user : slot->users())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getPointerOperand() == slot
                    && ValueReadsFrameOwner(store->getValueOperand(), visited))
                    return true;
            return false;
        }
        if (!readsOwner || llvm::isa<llvm::Constant>(base) || llvm::isa<llvm::Argument>(base)) return false;
        // `l[i]` and a unique owner's get() / `->` refer into their receiver. Any other call may answer with an
        // object that outlives the frame, as it may for a pointer return.
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(base); call != nullptr && call->arg_size() > 0)
        {
            const auto* symbol = compiler->FindSymbolForFunction(call->getCalledFunction());
            return (call->hasMetadata("cflat.core-unique.raw-read")
                    || (symbol != nullptr && symbol->IsMethod
                        && (symbol->ReturnType.IsAlias
                            || (!symbol->Parameters.empty()
                                && compiler->IsCoreUniqueType(symbol->Parameters.front().TypeName)))))
                && AddressIsInFrameOwner(call->getArgOperand(0), true, visited);
        }
        // `H* p = &x;`: a pointer local that only ever names objects of this frame.
        auto* load = llvm::dyn_cast<llvm::LoadInst>(base);
        auto* pointerSlot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
        bool namesFrameObject = false;
        if (pointerSlot != nullptr)
            for (llvm::User* user : pointerSlot->users())
            {
                auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (store == nullptr || store->getPointerOperand() != pointerSlot
                    || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand()))
                    continue;
                if (!AddressIsInFrameOwner(store->getValueOperand(), true, visited)) return false;
                namesFrameObject = true;
            }
        return namesFrameObject;
    }

// `move u` loads the owner and clears its slot: the read took the object, nothing there frees it.
static bool SlotIsClearedAfter(const llvm::LoadInst* load)
{
        const llvm::Value* slot = load->getPointerOperand()->stripInBoundsConstantOffsets();
        for (const llvm::Instruction* next = load->getNextNode(); next != nullptr; next = next->getNextNode())
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(next);
                store != nullptr && store->getPointerOperand()->stripInBoundsConstantOffsets() == slot)
                if (auto* cleared = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
                    cleared != nullptr && cleared->isNullValue())
                    return true;
        return false;
    }

// A value that is, on some path, the result of a call: a produced owner nothing else holds.
static bool ValueIsProducedByCall(llvm::Value* value, int depth = 0)
{
        if (value == nullptr || depth > 8) return false;
        if (llvm::isa<llvm::CallBase>(value)) return true;
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            return llvm::any_of(phi->incoming_values(),
                [&](llvm::Value* arm) { return ValueIsProducedByCall(arm, depth + 1); });
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return ValueIsProducedByCall(select->getTrueValue(), depth + 1)
                || ValueIsProducedByCall(select->getFalseValue(), depth + 1);
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        auto* slot = load != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
        return slot != nullptr && llvm::any_of(slot->users(), [&](llvm::User* user) {
            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            return store != nullptr && store->getPointerOperand() == slot
                && ValueIsProducedByCall(store->getValueOperand(), depth + 1);
        });
    }

bool MainListener::ValueReadsFrameOwner(llvm::Value* value, std::unordered_set<llvm::Value*>& visited)
{
        if (value == nullptr) return false;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            if (SlotIsClearedAfter(load)) return false;
            return AddressIsInFrameOwner(load->getPointerOperand(),
                IsOwnerStructType(*compilerLLVM, load->getType()), visited);
        }
        if (!visited.insert(value).second) return false;
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            return call->hasMetadata("cflat.core-unique.raw-read") && call->arg_size() > 0
                && AddressIsInFrameOwner(call->getArgOperand(0), true, visited);
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            return llvm::any_of(phi->incoming_values(),
                [&](llvm::Value* arm) { return ValueReadsFrameOwner(arm, visited); });
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return ValueReadsFrameOwner(select->getTrueValue(), visited)
                || ValueReadsFrameOwner(select->getFalseValue(), visited);
        if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value))
        {
            // `make().h`: the owner is a field of a temporary this statement frees.
            llvm::Value* whole = extract->getAggregateOperand();
            return (llvm::isa<llvm::CallBase>(whole) && IsOwnerStructType(*compilerLLVM, extract->getType())
                    && !IsOwnerStructType(*compilerLLVM, whole->getType()))
                || ValueReadsFrameOwner(whole, visited);
        }
        if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value))
            return ValueReadsFrameOwner(insert->getAggregateOperand(), visited)
                || ValueReadsFrameOwner(insert->getInsertedValueOperand(), visited);
        return false;
    }

void MainListener::LogFrameOwnerReturnedAsInterface(antlr4::ParserRuleContext* errCtx, const std::string& owner)
{
        const std::string interfaceName = SpellType(*compilerLLVM,
            LLVMBackend::TypeAndValue{ .TypeName = compilerLLVM->currentFunctionReturnTypeName });
        if (owner.empty())
            LogErrorContext(errCtx, std::format("cannot return a local owner as interface '{}' - this function frees "
                "the object on return. Declare the return type 'unique {}' to hand the object to the caller.",
                interfaceName, interfaceName));
        else
            LogErrorContext(errCtx, std::format("cannot return '{}' as interface '{}' - this function owns the object "
                "and frees it on return. Declare the return type 'unique {}' to hand the object to the caller.",
                owner, interfaceName, interfaceName));
    }

/*
 * `return h;` of a unique owner from a function whose interface return type does not own: the caller
 * borrows the object and the owner keeps it, exactly as for `N* get() { return h; }`. An owner that ends
 * with this frame has nothing to lend. False: not such a return, or the source gave its object up.
 */
bool MainListener::LendReturnedOwnerAsInterface(antlr4::ParserRuleContext* errCtx,
                                                LLVMBackend::NamedVariable& returnNV, llvm::Value*& value,
                                                bool slotReturn)
{
        auto* compiler = compilerLLVM;
        const auto& returnTV = compiler->currentFunctionReturnTV;
        const std::string interfaceName = compiler->ResolveTypeAlias(compiler->currentFunctionReturnTypeName);
        if ((value == nullptr && returnNV.Storage == nullptr) || returnTV.IsMove || !compiler->IsInterfaceType(interfaceName)
            || (returnTV.Pointer && !returnTV.IsNullable) || returnTV.IsArrayView
            || returnNV.TypeAndValue.Pointer || !compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName)
            || returnNV.IsExplicitMove
            || (returnNV.Storage == nullptr && ValueIsProducedByCall(value)))
            return false;
        const std::string owner = returnNV.CallerName.empty() || returnNV.FieldName.empty()
            ? returnNV.CallerName.get() : returnNV.CallerName + "." + returnNV.FieldName;
        std::unordered_set<llvm::Value*> visited;
        if (returnNV.Storage != nullptr ? AddressIsInFrameOwner(returnNV.Storage, true, visited)
                                        : ValueReadsFrameOwner(value, visited))
        {
            LogFrameOwnerReturnedAsInterface(errCtx, owner);
            return true;
        }
        if (slotReturn)
        {
            // An 'alias I' return is the address of an I slot: only a unique<I> holds one.
            const std::string held = MangledGenericArgument(*compiler, returnNV.TypeAndValue.TypeName);
            if (held != interfaceName)
            {
                const std::string shown = SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = interfaceName });
                LogErrorContext(errCtx, std::format("cannot return an owner of '{}' as 'alias {}' - there is no '{}' "
                    "value to refer to. Declare the return type '{}' to lend the object.",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = held }), shown, shown, shown));
            }
            return true;
        }
        if (value == nullptr) value = LoadNamedVariable(returnNV);
        if (!LendCoreUniqueToInterface(errCtx, returnNV, value, interfaceName)) return false;
        if (llvm::Value* boxed = compiler->ViewAsInterface(value, returnNV.TypeAndValue, nullptr, interfaceName))
        {
            value = boxed;
            returnNV.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = interfaceName, .IsInterface = true };
            returnNV.BaseType = boxed->getType();
        }
        returnNV.Primary = value;
        returnNV.IsAliasBorrow = false;
        compiler->lastOwningResult = false;
        compiler->lastCallReturnsOwned = false;
        return true;
    }

// T522: the texts a deferred interface-return borrow reports (same wording as the immediate checks).
static std::pair<std::string, std::string> DeferredInterfaceReturnTexts(LLVMBackend& compiler,
        const std::string& structName, const std::string& ifaceName)
{
        LLVMBackend::TypeAndValue interfaceType{ .TypeName = ifaceName };
        std::string frame;
        if (structName.empty())
            frame = std::format("cannot return a local value as interface '{}' - "
                "the interface fat pointer would dangle once this function returns; "
                "allocate the object on the heap and return the pointer", SpellType(compiler, interfaceType));
        else
        {
            LLVMBackend::TypeAndValue structType{ .TypeName = structName };
            frame = std::format("cannot return local value '{}' as interface '{}' - "
                "the interface fat pointer would dangle once this function returns; "
                "allocate on the heap ('new {}') and return the pointer",
                SpellType(compiler, structType), SpellType(compiler, interfaceType), SpellType(compiler, structType));
        }
        std::string alias = std::format(
            "cannot return a borrow of a local owner as interface '{}' - the "
            "owning local is freed when this function returns and a borrow "
            "cannot outlive its owner; return the owning local itself "
            "('return t;' from a 'move' function) or a heap object", SpellType(compiler, interfaceType));
        return { std::move(frame), std::move(alias) };
    }

namespace
{
/*
 * OWNRET: follows ONE pointer value forward over the body emitted so far, from the load that read it out of
 * an owning local to the return. A state is where the value sits (constant offsets of locals, SSA values)
 * plus the branch facts known on that path. A write to a place, a call that may write it or an unknown
 * shape drops the place, so the walk only answers "still held" when a path really keeps it there.
 */
struct HeldPointerWalk
{
    struct Place
    {
        llvm::Value* Base = nullptr; // an alloca (or a global, for a fact), or the SSA value itself
        int64_t Offset = 0;
        auto operator<=>(const Place&) const = default;
    };
    // What a path knows of an integer slot: its value lies in [Lower, Upper) (wrapping), one range per slot.
    struct Range
    {
        unsigned Width = 0;
        uint64_t Lower = 0;
        uint64_t Upper = 0;
        auto operator<=>(const Range&) const = default;
    };
    // The answer of any other test, keyed by its shape (operators and the slots it read), so the same question
    // asked again on the path gets the same answer. A test on a call result is never asked again.
    using Shape = std::vector<std::pair<const void*, int64_t>>;
    struct Answer
    {
        bool Holds = false;
        std::set<Place> Reads; // the slots read
        auto operator<=>(const Answer&) const = default;
    };
    struct State
    {
        std::set<Place> Slots;
        std::set<Place> Values;
        std::map<Place, Range> Facts;
        std::map<Shape, Answer> Answers;
        bool Followed = false; // the read of the pointer was passed on this path
        std::map<llvm::Value*, Place> Loads;   // loads whose slot is unchanged since
        std::map<Place, llvm::Value*> Stored;  // the condition a bool slot was last written from
        std::map<llvm::Value*, bool> Known;    // conditions this path settled
        auto operator<=>(const State&) const = default;
    };
    struct CallEffect
    {
        bool Unknown = false; // may keep the address, or write anywhere in the object
        std::vector<std::pair<int64_t, int64_t>> Written;
    };

    const LLVMBackend& Backend;
    const llvm::DataLayout& Layout;
    llvm::Function* Fn;
    std::map<llvm::Value*, llvm::DenseSet<llvm::BasicBlock*>> Readers;
    std::map<llvm::Value*, bool> Escapes;
    std::map<std::pair<llvm::Function*, unsigned>, CallEffect> Effects;
    // Owners whose scope already ended: the release that ends them frees what they hold, so it is not a
    // write that drops the held pointer (the return below still reaches it through the freed owner).
    std::set<const llvm::Value*> Released;

    static constexpr int64_t kUnknownOffset = INT64_MIN;

    bool ResolvePlace(llvm::Value* address, Place& place) const
    {
        llvm::APInt at(Layout.getIndexTypeSizeInBits(address->getType()), 0);
        llvm::Value* base = address->stripAndAccumulateConstantOffsets(Layout, at, true);
        place = { base, at.getSExtValue() };
        if (llvm::isa<llvm::AllocaInst>(base) || llvm::isa<llvm::GlobalVariable>(base)) return true;
        place = { llvm::getUnderlyingObject(base), kUnknownOffset };
        return llvm::isa<llvm::AllocaInst>(place.Base) || llvm::isa<llvm::GlobalVariable>(place.Base);
    }

    // What a call may do through its pointer argument `index`, from the callee's identity or finished body.
    const CallEffect& EffectOf(llvm::CallBase* call, unsigned index, int depth = 0)
    {
        static const CallEffect unknown{ true, {} };
        llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr || index >= callee->arg_size() || depth > 3) return unknown;
        auto [it, fresh] = Effects.try_emplace({ callee, index }, unknown);
        if (!fresh) return it->second;
        if (index == 0)
            if (const auto known = Backend.CallReceiverEffect(call); known.Object != nullptr && known.Object->isSized())
            {
                it->second = {};
                if (known.Writes) it->second.Written.push_back({ 0, (int64_t)Layout.getTypeStoreSize(known.Object) });
                return it->second;
            }
        if (callee == Fn || callee->isDeclaration() || callee->isVarArg()) return unknown;
        for (llvm::BasicBlock& block : *callee)
            if (block.getTerminatorOrNull() == nullptr) return unknown;
        CallEffect effect;
        std::vector<std::pair<llvm::Value*, int64_t>> work{ { callee->getArg(index), 0 } };
        for (size_t i = 0; i < work.size() && !effect.Unknown; ++i)
            for (llvm::Use& use : work[i].first->uses())
            {
                auto* user = use.getUser();
                const int64_t at = work[i].second;
                if (llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::ICmpInst>(user)) continue;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && use.getOperandNo() == 1)
                    effect.Written.push_back({ at,
                        (int64_t)Layout.getTypeStoreSize(store->getValueOperand()->getType()) });
                else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user))
                {
                    llvm::APInt step(Layout.getIndexTypeSizeInBits(gep->getType()), 0);
                    if (work.size() > 64 || !gep->accumulateConstantOffset(Layout, step)) effect.Unknown = true;
                    else work.push_back({ gep, at + step.getSExtValue() });
                }
                else if (auto* inner = llvm::dyn_cast<llvm::CallBase>(user);
                    inner != nullptr && inner->isArgOperand(&use))
                {
                    const CallEffect nested = EffectOf(inner, inner->getArgOperandNo(&use), depth + 1);
                    effect.Unknown = nested.Unknown;
                    for (auto [offset, size] : nested.Written) effect.Written.push_back({ at + offset, size });
                }
                else
                    effect.Unknown = true;
                if (effect.Unknown) break;
            }
        Effects[{ callee, index }] = effect;
        return Effects[{ callee, index }];
    }

    // The address of `base` is kept somewhere this walk does not follow: any call or store through an
    // unknown pointer may write it.
    bool AddressEscapes(llvm::Value* base)
    {
        auto [it, fresh] = Escapes.try_emplace(base, true);
        if (!fresh || !llvm::isa<llvm::AllocaInst>(base)) return it->second;
        std::vector<llvm::Value*> work{ base };
        for (size_t i = 0; i < work.size(); ++i)
            for (llvm::Use& use : work[i]->uses())
            {
                auto* user = use.getUser();
                if (llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::ICmpInst>(user)
                    || llvm::isa<llvm::IntrinsicInst>(user)
                    || (llvm::isa<llvm::StoreInst>(user) && use.getOperandNo() == 1))
                    continue;
                if (llvm::isa<llvm::GetElementPtrInst>(user) && work.size() < 256)
                {
                    work.push_back(user);
                    continue;
                }
                auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                if (call == nullptr || !call->isArgOperand(&use)
                    || EffectOf(call, call->getArgOperandNo(&use)).Unknown)
                    return true;
            }
        return Escapes[base] = false;
    }

    static bool Overlaps(const Place& held, int64_t heldSize, int64_t at, int64_t size)
    {
        return at == kUnknownOffset || (held.Offset < at + size && at < held.Offset + heldSize);
    }

    void Write(State& state, llvm::Value* base, int64_t at, int64_t size) const
    {
        const int64_t pointerSize = (int64_t)Layout.getPointerSize();
        std::erase_if(state.Slots, [&](const Place& held) {
            return held.Base == base && Overlaps(held, pointerSize, at, size); });
        std::erase_if(state.Facts, [&](const auto& fact) {
            return fact.first.Base == base && Overlaps(fact.first, 8, at, size); });
        std::erase_if(state.Loads, [&](const auto& load) {
            return load.second.Base == base && Overlaps(load.second, 8, at, size); });
        std::erase_if(state.Stored, [&](const auto& slot) {
            return slot.first.Base == base && Overlaps(slot.first, 1, at, size); });
        std::erase_if(state.Answers, [&](const auto& answer) {
            return std::ranges::any_of(answer.second.Reads, [&](const Place& read) {
                return read.Base == base && Overlaps(read, 8, at, size); }); });
    }

    void WriteUnknown(State& state, const llvm::Value* released = nullptr)
    {
        std::erase_if(state.Slots, [&](const Place& held) {
            return held.Base != released && AddressEscapes(held.Base); });
        std::erase_if(state.Facts, [&](const auto& fact) { return AddressEscapes(fact.first.Base); });
        std::erase_if(state.Loads, [&](const auto& load) { return AddressEscapes(load.second.Base); });
        std::erase_if(state.Stored, [&](const auto& slot) { return AddressEscapes(slot.first.Base); });
        std::erase_if(state.Answers, [&](const auto& answer) {
            return std::ranges::any_of(answer.second.Reads, [&](const Place& read) {
                return AddressEscapes(read.Base); }); });
    }

    // `result` is the object read at `from`: the held pointers inside it are now in the value.
    void ReadHeld(State& state, llvm::Value* result, const Place& from) const
    {
        const int64_t pointerSize = (int64_t)Layout.getPointerSize();
        const int64_t size = (int64_t)Layout.getTypeStoreSize(result->getType());
        std::vector<int64_t> found;
        for (const Place& held : state.Slots)
            if (held.Base == from.Base && held.Offset >= from.Offset
                && held.Offset + pointerSize <= from.Offset + size)
                found.push_back(held.Offset - from.Offset);
        for (int64_t inside : found) state.Values.insert({ result, inside });
    }

    void Step(State& state, llvm::Instruction& inst)
    {
        if (llvm::isa<llvm::PHINode>(inst)) return; // EnterPhis
        // A loop runs the instruction again: its old result is gone.
        std::erase_if(state.Values, [&](const Place& held) { return held.Base == &inst; });
        state.Loads.erase(&inst);
        state.Known.erase(&inst);
        std::erase_if(state.Stored, [&](const auto& slot) { return slot.second == &inst; });
        const int64_t pointerSize = (int64_t)Layout.getPointerSize();
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst))
        {
            Place from;
            if (!ResolvePlace(load->getPointerOperand(), from) || from.Offset == kUnknownOffset) return;
            if (load->getType()->isSingleValueType()) state.Loads[load] = from;
            // Read now: the slot may change before the branch that tests this value.
            if (load->getType()->isIntegerTy(1))
                if (const auto known = Evaluate(state, load)) state.Known[load] = *known;
            ReadHeld(state, load, from);
        }
        else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
        {
            Place to;
            llvm::Value* value = store->getValueOperand();
            if (!ResolvePlace(store->getPointerOperand(), to))
            {
                WriteUnknown(state);
                return;
            }
            Write(state, to.Base, to.Offset, (int64_t)Layout.getTypeStoreSize(value->getType()));
            if (to.Offset == kUnknownOffset) return;
            if (llvm::isa<llvm::AllocaInst>(to.Base))
                for (const Place& held : state.Values)
                    if (held.Base == value) state.Slots.insert({ to.Base, to.Offset + held.Offset });
            if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value))
                Narrow(state, to, llvm::ConstantRange(constant->getValue()));
            else if (value->getType()->isIntegerTy(1))
            {
                if (const auto known = Evaluate(state, value))
                    Narrow(state, to, llvm::ConstantRange(llvm::APInt(1, *known)));
                else
                    state.Stored[to] = value;
            }
        }
        else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(&inst))
        {
            const int64_t at = MainListener::AggregateIndexOffset(extract->getAggregateOperand()->getType(),
                extract->getIndices(), Layout);
            const int64_t size = (int64_t)Layout.getTypeStoreSize(extract->getType());
            std::vector<int64_t> found;
            for (const Place& held : state.Values)
                if (at >= 0 && held.Base == extract->getAggregateOperand() && held.Offset >= at
                    && held.Offset + pointerSize <= at + size)
                    found.push_back(held.Offset - at);
            for (int64_t inside : found) state.Values.insert({ extract, inside });
        }
        else if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(&inst))
        {
            const int64_t at = MainListener::AggregateIndexOffset(insert->getType(), insert->getIndices(), Layout);
            const int64_t size = (int64_t)Layout.getTypeStoreSize(insert->getInsertedValueOperand()->getType());
            std::vector<int64_t> found;
            for (const Place& held : state.Values)
                if (at >= 0 && held.Base == insert->getInsertedValueOperand()) found.push_back(at + held.Offset);
                else if (at >= 0 && held.Base == insert->getAggregateOperand()
                    && !Overlaps(held, pointerSize, at, size))
                    found.push_back(held.Offset);
            for (int64_t inside : found) state.Values.insert({ insert, inside });
        }
        else if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst))
        {
            if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
                intrinsic != nullptr && (intrinsic->isLifetimeStartOrEnd() || !intrinsic->mayWriteToMemory()
                    || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)))
                return;
            // unique<T>::get() reads the object, as a load of the pointer it holds would.
            if (Place from; Backend.IsCoreUniqueGet(call) && ResolvePlace(call->getArgOperand(0), from))
            {
                if (from.Offset != kUnknownOffset) ReadHeld(state, call, from);
                return;
            }
            // The scope-end destructor of an ended owner frees what it holds: the slot still counts as holding it.
            const llvm::Value* released = nullptr;
            if (Place at; call->arg_size() != 0 && Backend.IsDestructorCall(call)
                && ResolvePlace(call->getArgOperand(0), at) && Released.count(at.Base) != 0)
                released = at.Base;
            for (unsigned i = 0; i < call->arg_size(); ++i)
            {
                Place at;
                if (!call->getArgOperand(i)->getType()->isPointerTy()
                    || !ResolvePlace(call->getArgOperand(i), at) || at.Base == released) continue;
                const CallEffect& effect = EffectOf(call, i);
                if (effect.Unknown || at.Offset == kUnknownOffset) Write(state, at.Base, kUnknownOffset, 0);
                else for (auto [offset, size] : effect.Written) Write(state, at.Base, at.Offset + offset, size);
            }
            if (!llvm::isa<llvm::IntrinsicInst>(call)) WriteUnknown(state, released);
        }
        else if (inst.mayWriteToMemory())
            WriteUnknown(state);
    }

    // Appends the shape of `value` to `shape` and what it depends on to `reads`.
    static void AppendShape(const State& state, llvm::Value* value, Shape& shape, std::set<Place>& reads, int depth = 0)
    {
        if (auto load = state.Loads.find(value); load != state.Loads.end())
        {
            shape.push_back({ nullptr, llvm::Instruction::Load });
            shape.push_back({ load->second.Base, load->second.Offset });
            reads.insert(load->second);
            return;
        }
        auto* inst = llvm::dyn_cast<llvm::Instruction>(value);
        auto* call = llvm::dyn_cast<llvm::CallBase>(value);
        if (inst == nullptr || depth > 6 || (call != nullptr ? call->getCalledFunction() == nullptr
            : !llvm::isa<llvm::CmpInst, llvm::CastInst, llvm::BinaryOperator, llvm::GetElementPtrInst>(inst)))
        {
            shape.push_back({ value, 0 });
            return;
        }
        auto* compare = llvm::dyn_cast<llvm::CmpInst>(inst);
        shape.push_back({ inst->getType(), inst->getOpcode() });
        shape.push_back({ nullptr, compare != nullptr ? (int64_t)compare->getPredicate() : (int64_t)inst->getNumOperands() });
        // A call may answer differently each time (it may read or change anything).
        if (call != nullptr) reads.insert({ nullptr, kUnknownOffset });
        for (llvm::Value* operand : inst->operands()) AppendShape(state, operand, shape, reads, depth + 1);
    }

    // The shape of a test; a comparison and its inverse share one, with `inverted` telling them apart.
    static Shape ShapeOf(const State& state, llvm::Value* condition, std::set<Place>& reads, bool& inverted)
    {
        Shape shape;
        inverted = false;
        AppendShape(state, condition, shape, reads);
        if (auto* compare = llvm::dyn_cast<llvm::CmpInst>(condition); compare != nullptr && shape.size() > 1)
        {
            inverted = compare->getInversePredicate() < compare->getPredicate();
            if (inverted) shape[1].second = (int64_t)compare->getInversePredicate();
        }
        return shape;
    }

    static llvm::ConstantRange Possible(const State& state, const Place& slot, unsigned width)
    {
        const auto fact = state.Facts.find(slot);
        if (fact == state.Facts.end() || fact->second.Width != width) return llvm::ConstantRange::getFull(width);
        return llvm::ConstantRange(llvm::APInt(width, fact->second.Lower), llvm::APInt(width, fact->second.Upper));
    }

    // Narrows what `slot` may hold to `allowed`; false when nothing is left. A set a range cannot hold exactly
    // ("all but these") widens, which only keeps more paths.
    static bool Narrow(State& state, const Place& slot, const llvm::ConstantRange& allowed)
    {
        const unsigned width = allowed.getBitWidth();
        if (width > 64) return true;
        const auto narrowed = Possible(state, slot, width).intersectWith(allowed);
        if (narrowed.isEmptySet()) return false;
        if (narrowed.isFullSet()) state.Facts.erase(slot);
        else state.Facts[slot] = { width, narrowed.getLower().getZExtValue(), narrowed.getUpper().getZExtValue() };
        return true;
    }

    // `slot <test> constant` as far as the facts on the slot settle it.
    static std::optional<bool> Settled(const State& state, const Place& slot, llvm::CmpInst::Predicate test,
        llvm::ConstantInt* constant)
    {
        const auto possible = Possible(state, slot, constant->getBitWidth());
        const auto holds = llvm::ConstantRange::makeExactICmpRegion(test, constant->getValue());
        if (possible.isFullSet()) return std::nullopt;
        if (holds.contains(possible)) return true;
        return holds.inverse().contains(possible) ? std::optional<bool>(false) : std::nullopt;
    }

    // What this path knows of a condition. The followed pointer counts as not null: a path on which it is
    // null returns no freed object.
    std::optional<bool> Evaluate(const State& state, llvm::Value* condition, int depth = 0) const
    {
        if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) return constant->isOne();
        if (auto known = state.Known.find(condition); known != state.Known.end()) return known->second;
        if (depth > 8) return std::nullopt;
        if (auto* join = llvm::dyn_cast<llvm::BinaryOperator>(condition))
        {
            const auto left = Evaluate(state, join->getOperand(0), depth + 1);
            const auto right = Evaluate(state, join->getOperand(1), depth + 1);
            if (join->getOpcode() == llvm::Instruction::Xor && left && right) return *left != *right;
            const bool absorbing = join->getOpcode() == llvm::Instruction::Or;
            if (!absorbing && join->getOpcode() != llvm::Instruction::And) return std::nullopt;
            if (left == absorbing || right == absorbing) return absorbing;
            return left && right ? std::optional<bool>(!absorbing) : std::nullopt;
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(condition))
        {
            const auto onTrue = Evaluate(state, select->getTrueValue(), depth + 1);
            const auto onFalse = Evaluate(state, select->getFalseValue(), depth + 1);
            if (const auto test = Evaluate(state, select->getCondition(), depth + 1)) return *test ? onTrue : onFalse;
            return onTrue == onFalse ? onTrue : std::nullopt;
        }
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(condition))
        {
            Place asked;
            if (const auto notNull = Backend.CoreUniqueNullTest(call);
                notNull && ResolvePlace(call->getArgOperand(0), asked) && state.Slots.contains(asked))
                return notNull;
        }
        if (auto* compare = llvm::dyn_cast<llvm::ICmpInst>(condition))
        {
            llvm::Value* left = compare->getOperand(0);
            llvm::Value* right = compare->getOperand(1);
            if (compare->isEquality() && state.Values.contains({ left, 0 })
                && (llvm::isa<llvm::ConstantPointerNull>(right) || state.Values.contains({ right, 0 })))
                return llvm::isa<llvm::ConstantPointerNull>(right) == (compare->getPredicate() == llvm::CmpInst::ICMP_NE);
            auto* constant = llvm::dyn_cast<llvm::ConstantInt>(right);
            if (auto load = state.Loads.find(left); constant != nullptr && load != state.Loads.end())
                return Settled(state, load->second, compare->getPredicate(), constant);
        }
        else if (auto load = state.Loads.find(condition); load != state.Loads.end())
            return Settled(state, load->second, llvm::CmpInst::ICMP_EQ, llvm::ConstantInt::getTrue(condition->getContext()));
        std::set<Place> reads;
        bool inverted = false;
        const auto answer = state.Answers.find(ShapeOf(state, condition, reads, inverted));
        return answer != state.Answers.end() ? std::optional<bool>(answer->second.Holds != inverted) : std::nullopt;
    }

    // Narrows `state` with "condition is `taken`"; false when the path cannot be taken.
    bool Assume(State& state, llvm::Value* condition, bool taken, int depth = 0) const
    {
        if (const auto known = Evaluate(state, condition)) return *known == taken;
        if (depth > 8) return true;
        state.Known[condition] = taken;
        for (auto it = state.Stored.begin(); it != state.Stored.end();)
            if (it->second == condition)
            {
                Narrow(state, it->first, llvm::ConstantRange(llvm::APInt(1, taken)));
                it = state.Stored.erase(it);
            }
            else
                ++it;
        if (auto* join = llvm::dyn_cast<llvm::BinaryOperator>(condition))
        {
            llvm::Value* left = join->getOperand(0);
            llvm::Value* right = join->getOperand(1);
            const auto leftKnown = Evaluate(state, left);
            const auto rightKnown = Evaluate(state, right);
            if (join->getOpcode() == llvm::Instruction::Xor)
                return rightKnown ? Assume(state, left, taken != *rightKnown, depth + 1)
                    : !leftKnown || Assume(state, right, taken != *leftKnown, depth + 1);
            const bool absorbing = join->getOpcode() == llvm::Instruction::Or;
            if (!absorbing && join->getOpcode() != llvm::Instruction::And) return true;
            if (taken != absorbing)
                return Assume(state, left, taken, depth + 1) && Assume(state, right, taken, depth + 1);
            if (leftKnown) return Assume(state, right, taken, depth + 1);
            return !rightKnown || Assume(state, left, taken, depth + 1);
        }
        auto* compare = llvm::dyn_cast<llvm::ICmpInst>(condition);
        auto* constant = compare != nullptr ? llvm::dyn_cast<llvm::ConstantInt>(compare->getOperand(1)) : nullptr;
        if (auto load = state.Loads.find(constant != nullptr ? compare->getOperand(0) : condition); load != state.Loads.end())
        {
            const Place slot = load->second;
            if (constant != nullptr)
                return Narrow(state, slot, llvm::ConstantRange::makeExactICmpRegion(
                    taken ? compare->getPredicate() : compare->getInversePredicate(), constant->getValue()));
            if (auto written = state.Stored.find(slot); written != state.Stored.end())
                if (llvm::Value* source = written->second; !Assume(state, source, taken, depth + 1)) return false;
            return Narrow(state, slot, llvm::ConstantRange(llvm::APInt(1, taken)));
        }
        Answer answer;
        bool inverted = false;
        Shape shape = ShapeOf(state, condition, answer.Reads, inverted);
        answer.Holds = taken != inverted;
        if (!answer.Reads.empty() && !answer.Reads.contains({ nullptr, kUnknownOffset }))
            state.Answers.insert_or_assign(std::move(shape), std::move(answer));
        return true;
    }

    // The phi results of `successor` when entered from `block`.
    void EnterPhis(State& state, llvm::BasicBlock* block, llvm::BasicBlock* successor) const
    {
        const State before = state;
        for (llvm::PHINode& phi : successor->phis())
        {
            llvm::Value* incoming = phi.getIncomingValueForBlock(block);
            std::erase_if(state.Values, [&](const Place& held) { return held.Base == &phi; });
            state.Known.erase(&phi);
            for (const Place& held : before.Values)
                if (held.Base == incoming) state.Values.insert({ &phi, held.Offset });
            if (phi.getType()->isIntegerTy(1))
                if (const auto known = Evaluate(before, incoming)) state.Known[&phi] = *known;
        }
    }

    // Some other block may read `value`, directly or through the conditions built on it.
    static bool ReadOutside(llvm::Value* value, llvm::BasicBlock* block, int depth = 0)
    {
        return std::ranges::any_of(value->users(), [&](llvm::User* user) {
            auto* reader = llvm::dyn_cast<llvm::Instruction>(user);
            return reader != nullptr && (reader->getParent() != block || llvm::isa<llvm::PHINode>(reader)
                || llvm::isa<llvm::StoreInst>(reader)
                || (depth < 4 && reader->getType()->isIntegerTy(1) && ReadOutside(reader, block, depth + 1)));
        });
    }

    // `value` decides a branch, directly or through the arithmetic, tests and bool stores built on it.
    static bool FeedsTest(llvm::Value* value)
    {
        std::vector<llvm::Value*> work{ value };
        std::set<llvm::Value*> seen{ value };
        for (size_t i = 0; i < work.size() && i < 64; ++i)
            for (llvm::User* user : work[i]->users())
            {
                if (llvm::isa<llvm::BranchInst, llvm::SwitchInst>(user)) return true;
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                {
                    if (store->getValueOperand() == work[i] && work[i]->getType()->isIntegerTy(1)) return true;
                }
                else if (llvm::isa<llvm::CmpInst, llvm::CastInst, llvm::BinaryOperator, llvm::SelectInst,
                             llvm::PHINode>(user) && seen.insert(user).second)
                    work.push_back(user);
            }
        return false;
    }

    // The blocks from which some block reading `base` into a test can still be reached: a fact is dead
    // elsewhere, and dropping it keeps a run of unrelated tests from multiplying the states.
    bool ReadLater(llvm::Value* base, llvm::BasicBlock* from)
    {
        auto [it, fresh] = Readers.try_emplace(base);
        if (!fresh) return it->second.contains(from);
        std::vector<llvm::BasicBlock*> blocks;
        std::vector<llvm::Value*> addresses{ base };
        for (size_t i = 0; i < addresses.size(); ++i)
            for (llvm::User* user : addresses[i]->users())
                if (llvm::isa<llvm::GEPOperator>(user)) addresses.push_back(user);
                else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load != nullptr && load->getFunction() == Fn
                    && FeedsTest(load) && it->second.insert(load->getParent()).second)
                    blocks.push_back(load->getParent());
        while (!blocks.empty())
        {
            llvm::BasicBlock* block = blocks.back();
            blocks.pop_back();
            for (llvm::BasicBlock* before : llvm::predecessors(block))
                if (it->second.insert(before).second) blocks.push_back(before);
        }
        return it->second.contains(from);
    }

    // One return the walk judges: the value it hands out, read by `Last`, and the owners live there.
    struct Target
    {
        llvm::Value* Returned = nullptr;
        llvm::Instruction* Last = nullptr;
        const std::set<llvm::AllocaInst*>* Owners = nullptr;
        bool* Held = nullptr;
        int64_t Inside = 0;                 // where the pointer sits in Returned
        llvm::Value* MovedOut = nullptr;    // the owner this return moves out
    };

    // Walks every path from the entry through `origin`, which reads the pointer at `inside` of its result out of
    // `owner`, and marks each target reached with its returned value and an owning slot both holding that pointer.
    // A path on which no owning slot holds the pointer ends unless it can reach the read again or a block in
    // `refill` (one that may store a followed pointer into an owner). `steps` is the budget the whole function
    // shares: once it runs out, a target not marked yet is accepted.
    template <typename Owns, typename Owning>
    void MarkHeldReturns(llvm::Instruction* origin, Place owner, int64_t inside,
        const std::map<llvm::BasicBlock*, std::vector<Target>>& targets, const Owns& owns, const Owning& owning,
        const std::set<llvm::BasicBlock*>& refill, int64_t& steps)
    {
        struct Item { llvm::BasicBlock* Block; State Start; };
        std::vector<Item> work;
        work.push_back({ &Fn->getEntryBlock(), State{} });
        std::map<llvm::BasicBlock*, std::set<State>> seen;
        std::set<llvm::BasicBlock*> reachesOrigin{ origin->getParent() };
        for (std::vector<llvm::BasicBlock*> blocks{ origin->getParent() }; !blocks.empty();)
        {
            llvm::BasicBlock* block = blocks.back();
            blocks.pop_back();
            for (llvm::BasicBlock* before : llvm::predecessors(block))
                if (reachesOrigin.insert(before).second) blocks.push_back(before);
        }
        std::set<llvm::Value*> returned;
        for (const auto& [block, list] : targets)
            for (const Target& target : list) returned.insert(target.Returned);
        auto dead = [&](llvm::Value* value) {
            auto* made = llvm::dyn_cast<llvm::Instruction>(value);
            return !returned.contains(value) && made != nullptr && !ReadOutside(value, made->getParent());
        };
        auto enter = [&](State next, llvm::BasicBlock* from, llvm::BasicBlock* successor) {
            EnterPhis(next, from, successor);
            if (!reachesOrigin.contains(successor) && (!next.Followed
                || (!std::ranges::any_of(next.Slots, owning) && !refill.contains(successor))))
                return;
            std::erase_if(next.Values, [&](const Place& held) { return dead(held.Base); });
            std::erase_if(next.Loads, [&](const auto& load) { return dead(load.first); });
            std::erase_if(next.Known, [&](const auto& known) { return dead(known.first); });
            std::erase_if(next.Facts, [&](const auto& fact) { return !ReadLater(fact.first.Base, successor); });
            std::erase_if(next.Stored, [&](const auto& slot) { return !ReadLater(slot.first.Base, successor); });
            std::erase_if(next.Answers, [&](const auto& answer) {
                return std::ranges::any_of(answer.second.Reads, [&](const Place& read) {
                    return !ReadLater(read.Base, successor); }); });
            // Nothing on this path holds the pointer any more: it merges with the paths that never read it.
            if (next.Followed && next.Slots.empty() && next.Values.empty()) next.Followed = false;
            if (seen[successor].insert(next).second) work.push_back({ successor, std::move(next) });
        };
        while (!work.empty() && --steps >= 0)
        {
            Item item = std::move(work.back());
            work.pop_back();
            State& state = item.Start;
            const auto here = targets.find(item.Block);
            size_t judged = 0;
            for (llvm::Instruction& inst : *item.Block)
            {
                if (inst.isTerminator()) break;
                Step(state, inst);
                if (&inst == origin)
                {
                    // From here on the walk follows what this read produced, not an earlier pass's pointer.
                    state.Slots = { owner };
                    state.Values = { { origin, inside } };
                    state.Followed = true;
                }
                if (here == targets.end()) continue;
                for (const Target& target : here->second)
                {
                    if (&inst != target.Last) continue;
                    ++judged;
                    if (target.Returned != origin && state.Values.contains({ target.Returned, target.Inside })
                        && std::ranges::any_of(state.Slots, [&](const Place& slot) { return owns(slot, target); }))
                        *target.Held = true;
                }
                if (judged == here->second.size()) break;
            }
            // A return ends its path.
            if (here != targets.end()) continue;
            auto* end = item.Block->getTerminatorOrNull();
            if (end == nullptr) continue;
            if (auto* choice = llvm::dyn_cast<llvm::SwitchInst>(end))
            {
                // A case knows `condition == value`, the default every case's `!=`, as an if-chain would.
                const auto load = state.Loads.find(choice->getCondition());
                State other = state;
                bool otherOpen = true;
                for (auto& option : choice->cases())
                {
                    State next = state;
                    const llvm::ConstantRange value(option.getCaseValue()->getValue());
                    if (load != state.Loads.end())
                    {
                        if (!Narrow(next, load->second, value)) continue;
                        otherOpen = otherOpen && Narrow(other, load->second, value.inverse());
                    }
                    enter(std::move(next), item.Block, option.getCaseSuccessor());
                }
                if (otherOpen) enter(std::move(other), item.Block, choice->getDefaultDest());
                continue;
            }
            auto* branch = llvm::dyn_cast<llvm::BranchInst>(end);
            for (unsigned i = 0; i < end->getNumSuccessors(); ++i)
            {
                State next = state;
                if (branch != nullptr && branch->isConditional() && branch->getSuccessor(0) != branch->getSuccessor(1)
                    && !Assume(next, branch->getCondition(), i == 0))
                    continue;
                enter(std::move(next), item.Block, end->getSuccessor(i));
            }
        }
    }
};
}

// OWNRET: true when the owner at `offset` of a local of type `type` frees the pointer it holds there for
// certain: a `unique` field or wrapper, or the buffer of a core container. A raw field does not, whatever
// the struct's own destructor says.
static bool CertainOwningPointerAt(const LLVMBackend* compiler, const llvm::DataLayout& layout,
        llvm::Type* type, int64_t offset)
{
        for (auto* structure = llvm::dyn_cast<llvm::StructType>(type);
             structure != nullptr && structure->hasName() && !structure->isOpaque();
             structure = llvm::dyn_cast<llvm::StructType>(type))
        {
            const std::string name = structure->getName().str();
            if (compiler->IsCoreUniqueType(name)) return true;
            const llvm::StructLayout* fields = layout.getStructLayout(structure);
            if (offset < 0 || (uint64_t)offset >= fields->getSizeInBytes()) return false;
            const unsigned index = fields->getElementContainingOffset((uint64_t)offset);
            offset -= (int64_t)fields->getElementOffset(index);
            type = structure->getElementType(index);
            if (type->isPointerTy())
                return offset == 0 && (compiler->IsCoreBufferOwnerType(name)
                    || (compiler->IsDataStructure(name) && compiler->IsOwningStructField(name, index)));
        }
        return false;
}

// OWNRET: the walk budget of one function: a base, plus a share per block.
static constexpr int64_t kOwnerBorrowStepBase = 2048;
static constexpr int64_t kOwnerBorrowStepsPerBlock = 4;

// OWNRET: the returns of one function that hand out a pointer read back from a local, judged together once the
// body is complete: one walk per owner read answers every return.
struct MainListener::OwnerBorrowReturns
{
    struct Return
    {
        llvm::WeakVH Value;
        llvm::WeakVH Last;
        std::set<llvm::AllocaInst*> Owners; // the owning locals live at the return
        bool Held = false;
        llvm::Value* MovedOut = nullptr;    // the owner moved out by this return, never a borrow
    };
    std::vector<Return> Returns;
    bool Judged = false;

    void Judge(const LLVMBackend& compiler)
    {
        Judged = true;
        llvm::Function* fn = nullptr;
        std::map<llvm::BasicBlock*, std::vector<HeldPointerWalk::Target>> targets;
        std::vector<llvm::Value*> sources;
        std::unordered_set<llvm::Value*> seen;
        for (const Return& ret : Returns)
            if (auto* last = llvm::dyn_cast_or_null<llvm::Instruction>(static_cast<llvm::Value*>(ret.Last));
                last != nullptr && last->getParent() != nullptr)
            {
                fn = last->getFunction();
                break;
            }
        if (fn == nullptr) return;
        // An owner whose scope ended (before this return, or in a loop around it) is judged like a live one.
        const std::vector<llvm::AllocaInst*> endedSlots = compiler.EndedOwnerSlots(fn);
        const std::set<llvm::AllocaInst*> ended(endedSlots.begin(), endedSlots.end());
        if (ended.empty() && std::ranges::none_of(Returns, [](const Return& ret) { return !ret.Owners.empty(); }))
            return;
        const llvm::DataLayout& layout = fn->getParent()->getDataLayout();
        const int64_t pointerSize = (int64_t)layout.getPointerSize();
        llvm::Type* fatType = compiler.GetFatPtrType();
        auto addSource = [&](llvm::Value* next) {
            if (next != nullptr && !llvm::isa<llvm::Constant>(next) && seen.insert(next).second) sources.push_back(next);
        };
        bool fatTarget = false;
        for (Return& ret : Returns)
        {
            auto* last = llvm::dyn_cast_or_null<llvm::Instruction>(static_cast<llvm::Value*>(ret.Last));
            llvm::Value* value = ret.Value;
            if (last == nullptr || value == nullptr || last->getParent() == nullptr || last->getFunction() != fn)
                continue;
            // An interface value holds the followed pointer in its data half.
            const bool fat = value->getType() == fatType;
            fatTarget = fatTarget || fat;
            targets[last->getParent()].push_back(
                { value, last, &ret.Owners, &ret.Held, fat ? pointerSize : 0, ret.MovedOut });
            addSource(value);
        }
        HeldPointerWalk walk{ compiler, layout, fn, {}, {}, {} };
        walk.Released.insert(ended.begin(), ended.end());
        // The pointer and interface locals whose address stays in this function, with their stores by block.
        std::map<llvm::AllocaInst*, std::map<llvm::BasicBlock*, std::vector<llvm::StoreInst*>>> storedInto;
        std::set<llvm::AllocaInst*> escaped;
        auto carries = [&](llvm::Type* type) { return type->isPointerTy() || type == fatType; };
        for (llvm::BasicBlock& block : *fn)
            for (llvm::Instruction& inst : block)
                for (llvm::Use& use : inst.operands())
                {
                    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(use.get());
                    if (slot == nullptr || !carries(slot->getAllocatedType())) continue;
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                    if (store != nullptr && use.getOperandNo() == 1 && carries(store->getValueOperand()->getType()))
                        storedInto[slot][&block].push_back(store);
                    else if (!(llvm::isa<llvm::LoadInst>(inst) && carries(inst.getType()))
                        && !(llvm::isa<llvm::GetElementPtrInst>(inst) && std::ranges::all_of(inst.users(),
                            [](const llvm::User* user) { return llvm::isa<llvm::LoadInst>(user); }))
                        && !llvm::isa<llvm::LifetimeIntrinsic, llvm::DbgInfoIntrinsic>(inst))
                        escaped.insert(slot);
                }
        // The values of the stores that reach `load`. A block entry already searched for a slot has added its own.
        std::map<llvm::AllocaInst*, std::set<llvm::BasicBlock*>> searched;
        auto addReachingStores = [&](llvm::LoadInst* load, llvm::AllocaInst* slot) {
            const auto stored = storedInto.find(slot);
            if (stored == storedInto.end()) return;
            llvm::BasicBlock* home = load->getParent();
            if (const auto local = stored->second.find(home); local != stored->second.end())
                for (auto store = local->second.rbegin(); store != local->second.rend(); ++store)
                    if ((*store)->comesBefore(load))
                    {
                        addSource((*store)->getValueOperand());
                        return;
                    }
            std::set<llvm::BasicBlock*>& visited = searched[slot];
            std::vector<llvm::BasicBlock*> work(llvm::pred_begin(home), llvm::pred_end(home));
            while (!work.empty())
            {
                llvm::BasicBlock* block = work.back();
                work.pop_back();
                if (!visited.insert(block).second) continue;
                if (const auto local = stored->second.find(block); local != stored->second.end())
                    addSource(local->second.back()->getValueOperand());
                else
                    work.insert(work.end(), llvm::pred_begin(block), llvm::pred_end(block));
            }
        };
        // Every read out of an owner that may flow, through locals, into a returned value: searched back
        // from the returns, so an owner no returned value can reach is never walked.
        struct Origin { llvm::Instruction* Read; HeldPointerWalk::Place Owner; int64_t Inside; };
        std::vector<Origin> origins;
        auto addOrigins = [&](llvm::Instruction* read, llvm::Value* address) {
            HeldPointerWalk::Place from;
            if (!walk.ResolvePlace(address, from) || from.Offset == HeldPointerWalk::kUnknownOffset
                || !llvm::isa<llvm::AllocaInst>(from.Base))
                return;
            for (int64_t inside = 0; inside + pointerSize <= (int64_t)layout.getTypeStoreSize(read->getType());
                 inside += pointerSize)
                if ((read->getType() != fatType || inside != 0) && CertainOwningPointerAt(&compiler, layout,
                        llvm::cast<llvm::AllocaInst>(from.Base)->getAllocatedType(), from.Offset + inside))
                    origins.push_back({ read, { from.Base, from.Offset + inside }, inside });
        };
        for (size_t i = 0; i < sources.size() && i < 4096; ++i)
        {
            llvm::Value* source = sources[i];
            if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(source))
                addSource(extract->getAggregateOperand());
            // An interface is also built from its data half, or joined from several arms.
            if (source->getType() == fatType)
            {
                if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(source))
                {
                    addSource(insert->getAggregateOperand());
                    addSource(insert->getInsertedValueOperand());
                }
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(source))
                    for (llvm::Value* incoming : phi->incoming_values()) addSource(incoming);
            }
            // An interface borrow of an owner may be read with unique<T>::get().
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(source);
                call != nullptr && fatTarget && compiler.IsCoreUniqueGet(call))
                addOrigins(call, call->getArgOperand(0));
            auto* load = llvm::dyn_cast<llvm::LoadInst>(source);
            if (load == nullptr) continue;
            addOrigins(load, load->getPointerOperand());
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot != nullptr && !escaped.contains(slot)) addReachingStores(load, slot);
        }
        if (origins.empty()) return;
        // The blocks from which a store that may hand a followed pointer to an owner is reachable.
        std::set<llvm::BasicBlock*> refill;
        std::vector<llvm::BasicBlock*> blocks;
        for (llvm::BasicBlock& block : *fn)
            for (llvm::Instruction& inst : block)
            {
                auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                HeldPointerWalk::Place to;
                if (store == nullptr || !llvm::isa<llvm::LoadInst, llvm::ExtractValueInst, llvm::InsertValueInst,
                        llvm::PHINode>(store->getValueOperand())
                    || !walk.ResolvePlace(store->getPointerOperand(), to) || !llvm::isa<llvm::AllocaInst>(to.Base))
                    continue;
                llvm::Type* type = llvm::cast<llvm::AllocaInst>(to.Base)->getAllocatedType();
                const int64_t whole = (int64_t)layout.getTypeStoreSize(type);
                const bool unknown = to.Offset == HeldPointerWalk::kUnknownOffset;
                const int64_t end = unknown ? whole
                    : std::min(whole, to.Offset + (int64_t)layout.getTypeStoreSize(store->getValueOperand()->getType()));
                for (int64_t at = unknown ? 0 : (to.Offset + pointerSize - 1) / pointerSize * pointerSize;
                     at + pointerSize <= end; at += pointerSize)
                    if (CertainOwningPointerAt(&compiler, layout, type, at) && refill.insert(&block).second)
                    {
                        blocks.push_back(&block);
                        break;
                    }
            }
        while (!blocks.empty())
        {
            llvm::BasicBlock* block = blocks.back();
            blocks.pop_back();
            for (llvm::BasicBlock* before : llvm::predecessors(block))
                if (refill.insert(before).second) blocks.push_back(before);
        }
        auto owning = [&](const HeldPointerWalk::Place& place) {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(place.Base);
            return slot != nullptr && CertainOwningPointerAt(&compiler, layout, slot->getAllocatedType(), place.Offset);
        };
        auto owns = [&](const HeldPointerWalk::Place& place, const HeldPointerWalk::Target& target) {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(place.Base);
            return slot != nullptr && (target.Owners->contains(slot) || (ended.contains(slot) && slot != target.MovedOut))
                && CertainOwningPointerAt(&compiler, layout, slot->getAllocatedType(), place.Offset);
        };
        // One budget for the whole function, linear in its size: past it the returns left are accepted.
        int64_t steps = kOwnerBorrowStepBase + kOwnerBorrowStepsPerBlock * (int64_t)fn->size();
        for (const Origin& origin : origins)
            if (steps > 0 && std::ranges::any_of(Returns, [](const Return& ret) { return !ret.Held; }))
                walk.MarkHeldReturns(origin.Read, origin.Owner, origin.Inside, targets, owns, owning, refill, steps);
    }
};

// OWNRET: records the raw pointer `value` returned here when it may be a borrow of an owning local (not
// `returned`); the function's returns are judged together at body end, which logs `message` for this one.
void MainListener::DeferOwnerBorrowReturnCheck(antlr4::ParserRuleContext* ctx, llvm::Value* value,
        llvm::Value* returned, const std::string& message)
{
        auto* compiler = compilerLLVM;
        llvm::BasicBlock* here = compiler->builder->GetInsertBlock();
        // Only a pointer read back from a local can have been borrowed from one; an interface may also be a join.
        if (here == nullptr || here->empty() || value == nullptr
            || (value->getType() == compiler->GetFatPtrType() ? !llvm::isa<llvm::Instruction>(value)
                                                              : !llvm::isa<llvm::LoadInst>(value)))
            return;
        llvm::Function* fn = here->getParent();
        // The struct locals in scope, each judged by its oldest binding (an alias local shares its owner's slot).
        std::map<llvm::AllocaInst*, const LLVMBackend::NamedVariable*> bound;
        auto order = [](const LLVMBackend::NamedVariable& nv) { return nv.BindOrder != 0 ? nv.BindOrder : ~uint64_t{ 0 }; };
        auto consider = [&](const LLVMBackend::NamedVariable& nv) {
            auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(nv.Storage);
            if (slot == nullptr || slot == returned || slot->getFunction() != fn || !slot->getAllocatedType()->isStructTy())
                return;
            auto [it, fresh] = bound.try_emplace(slot, &nv);
            if (!fresh && order(nv) < order(*it->second)) it->second = &nv;
        };
        for (const auto& frame : compiler->stackNamedVariable)
        {
            for (const auto& [name, nv] : frame.namedVariable) consider(nv);
            for (const auto& [name, nv] : frame.functionArgument) consider(nv);
        }
        std::set<llvm::AllocaInst*> owners;
        // A borrowed parameter or a shallow alias copy is not destroyed here.
        for (const auto& [slot, owner] : bound)
            if (compiler->IsOwnerVariable(*owner))
                owners.insert(slot);
        // No live owner here is not the end: an owner whose scope ends later (or in a loop) is judged at body end.
        auto& group = ownerBorrowReturns_[fn];
        if (group == nullptr || group->Judged) group = std::make_shared<OwnerBorrowReturns>();
        const size_t index = group->Returns.size();
        group->Returns.push_back({ llvm::WeakVH(value), llvm::WeakVH(&here->back()), std::move(owners), false, returned });
        LLVMBackend::PendingReturnDangleCheck check;
        check.Block = here;
        check.Line = static_cast<int>(ctx->getStart()->getLine());
        check.Col = static_cast<int>(ctx->getStart()->getCharPositionInLine());
        check.AliasMessage = message;
        check.OwnerStillHolds = [compiler, group, index] {
            if (!group->Judged) group->Judge(*compiler);
            return group->Returns[index].Held;
        };
        compiler->RecordPendingReachingSlotCheck(std::move(check));
}

PointerValueRootKind MainListener::RefuseInterfaceReturnPointerRoot(antlr4::ParserRuleContext* ctx,
        llvm::Value* value, const std::string& structName, const std::string& ifaceName,
        bool memberAddressOfOwner, bool splitJoinArms) {
        auto* compiler = Compiler(ctx);
        // A '?:' / '??' join is judged arm by arm: a '??' slot would read as an alias of its arms.
        std::vector<llvm::Value*> arms{ value };
        for (size_t i = 0; splitJoinArms && i < arms.size() && arms.size() < 64; )
        {
            auto joined = CollectPointerJoinArms(arms[i]);
            if (joined.empty()) { ++i; continue; }
            arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(i));
            for (const auto& arm : joined)
                if (arm.Value != nullptr && !llvm::isa<llvm::ConstantPointerNull>(arm.Value)) arms.push_back(arm.Value);
        }
        std::vector<LLVMBackend::DeferredCallBorrow> deferred;
        PointerValueRootKind rootKind = PointerValueRootKind::Borrowed;
        bool unproven = false;
        // Only a loop still open can add a back edge into emitted blocks: elsewhere the answer is final.
        std::vector<ReachingSlotSnapshot> rechecks;
        auto* savedSink = SwapReachingSlotSink(loopBreakMovedStates_.empty() ? nullptr : &rechecks);
        for (llvm::Value* arm : arms)
        {
            std::vector<LLVMBackend::DeferredCallBorrow> armDeferred;
            const PointerValueRootKind armKind = PointerRootKindDeferring(arm, compiler, armDeferred);
            const bool armUnproven = TakeUnprovenPointerRoot();
            if (static_cast<int>(armKind) > static_cast<int>(rootKind))
            {
                rootKind = armKind;
                unproven = armUnproven;
            }
            deferred.insert(deferred.end(), armDeferred.begin(), armDeferred.end());
        }
        SwapReachingSlotSink(savedSink);
        // OWNRET: a pointer reached through a live owning local's storage (`T* q = o; return q as IThing;`).
        if (rootKind != PointerValueRootKind::FrameLocal && rootKind != PointerValueRootKind::AliasOfOwnedLocal)
            for (llvm::Value* arm : arms)
                DeferOwnerBorrowReturnCheck(ctx, arm, nullptr, DeferredInterfaceReturnTexts(*compiler, structName, ifaceName).second);
        if (rootKind != PointerValueRootKind::FrameLocal
            && rootKind != PointerValueRootKind::AliasOfOwnedLocal && !rechecks.empty())
        {
            auto [frame, alias] = DeferredInterfaceReturnTexts(*compiler, structName, ifaceName);
            RecordReachingSlotRechecks(rechecks, ctx, frame, alias, nullptr, false);
        }
        if (rootKind != PointerValueRootKind::FrameLocal
            && rootKind != PointerValueRootKind::AliasOfOwnedLocal && !deferred.empty())
        {
            auto [frame, alias] = DeferredInterfaceReturnTexts(*compiler, structName, ifaceName);
            compiler->RecordDeferredReturnBorrow(std::move(deferred), std::move(frame),
                std::move(alias), ctx->getStart()->getLine(),
                ctx->getStart()->getCharPositionInLine(),
                UnprovenInterfaceReturnText(*compiler, ifaceName));
        }
        // `&hp->first` folds to `hp` in IR (field 0): a member address of an owning local is a borrow.
        if (rootKind == PointerValueRootKind::OwnedLocal && memberAddressOfOwner)
            rootKind = PointerValueRootKind::AliasOfOwnedLocal;
        if (rootKind == PointerValueRootKind::FrameLocal)
            LogInterfaceReturnDangle(ctx, structName, ifaceName, unproven);
        else if (rootKind == PointerValueRootKind::AliasOfOwnedLocal)
            LogErrorContext(ctx, std::format(
                "cannot return a borrow of a local owner as interface '{}' - the "
                "owning local is freed when this function returns and a borrow "
                "cannot outlive its owner; return the owning local itself "
                "('return t;' from a 'move' function) or a heap object",
                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
        return rootKind;
    }

LLVM_ATTRIBUTE_NOINLINE static bool IsNamedIdentityCastOperand(
    LLVMBackend* compiler, antlr4::tree::ParseTree* node,
    const LLVMBackend::NamedVariable& value)
{
    // The cast target must be exactly the storage owner's type (identity cast).
    auto isIdentity = [&]() {
        if (value.Storage == nullptr) return false;
        const auto* source = compiler->FindVariableByStorage(value.Storage);
        return source != nullptr
            && compiler->ResolveTypeAlias(source->TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(value.TypeAndValue.TypeName)
            && source->TypeAndValue.Pointer == value.TypeAndValue.Pointer
            && source->TypeAndValue.ElemPointer == value.TypeAndValue.ElemPointer
            && source->TypeAndValue.IsArrayView == value.TypeAndValue.IsArrayView
            && source->TypeAndValue.ConstMask == value.TypeAndValue.ConstMask;
    };
    bool sawCast = false;
    while (node != nullptr)
    {
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
        {
            if (primary->expression() != nullptr && primary->children.size() == 3)
            {
                node = primary->expression();
                continue;
            }
            if (primary->genericIdentifier() != nullptr && primary->children.size() == 1)
                return !sawCast || isIdentity();
        }
        // `(T)(local = rhs)`: the assignment's value is its destination, like `(local = rhs)`.
        if (auto* assign = RuleAs<CFlatParser::AssignmentExpressionContext>(node);
            assign != nullptr && assign->assignmentOperator() != nullptr)
            return sawCast && isIdentity();
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
            cast != nullptr && cast->castTypeName() != nullptr
                && cast->castExpression() != nullptr)
        {
            sawCast = true;
            node = cast->castExpression();
            continue;
        }
        auto* ctx = TreeAs<antlr4::ParserRuleContext>(node);
        if (ctx == nullptr || ctx->children.size() != 1) return false;
        node = ctx->children[0];
    }
    return false;
}

/*
 * The whole `return <expr>;` lowering: ownership classification, the escape / dangle
 * gates, owned-temp flushing and the interface upcast. An expression-body lambda
 * (`=> expr`) is `=> { return expr; }`, so it calls this instead of a bare
 * CreateReturnCall - otherwise none of the above runs inside its body.
 */
std::map<std::pair<std::string, std::string>, size_t>
MainListener::CollectCxxReferenceMembers(const std::string& resolvedType) const
{
    std::map<std::pair<std::string, std::string>, size_t> required;
    auto* compiler = compilerLLVM;
    if (compiler == nullptr) return required;
    std::unordered_set<std::string> activeTypes;
    std::function<void(const std::string&, size_t)> collectReferences;
    collectReferences = [&](const std::string& inputType, size_t multiplicity) {
        if (multiplicity == 0) return;
        const std::string typeName = compiler->ResolveTypeAlias(inputType);
        if (!activeTypes.insert(typeName).second) return;
        const auto data = compiler->GetDataStructure(typeName);
        if (data.StructType != nullptr)
        {
            for (const auto& field : data.StructFields)
            {
                if (compiler->IsForeignCxxAggregateClass(typeName))
                {
                    std::string spelling;
                    bool isReference = false;
                    if (compiler->CxxRecordFieldTypeSpelling(
                            typeName, field.VariableName, spelling, &isReference)
                        && isReference)
                    {
                        required[{typeName, field.VariableName}] += multiplicity;
                        continue;
                    }
                }
                if (field.Pointer || field.ElemPointer || field.IsArrayView) continue;
                size_t count = multiplicity;
                if (field.ConstArraySize > 0
                    && static_cast<uint64_t>(field.ConstArraySize)
                        <= std::numeric_limits<size_t>::max() / count)
                    count *= static_cast<size_t>(field.ConstArraySize);
                for (int64_t dimension : field.Rare.get().ConstInnerDimensions)
                    if (dimension > 0 && static_cast<uint64_t>(dimension)
                        <= std::numeric_limits<size_t>::max() / count)
                        count *= static_cast<size_t>(dimension);
                collectReferences(field.TypeName, count);
            }
            if (compiler->IsForeignCxxAggregateClass(typeName))
                for (size_t i = 0; i < compiler->CxxAggregateBaseCount(typeName); ++i)
                    if (const std::string base = compiler->CxxAggregateBaseTypeAt(typeName, i);
                        !base.empty())
                        collectReferences(base, multiplicity);
        }
        activeTypes.erase(typeName);
    };
    collectReferences(resolvedType, 1);
    return required;
}

bool MainListener::CxxArgumentRootedInFrame(llvm::Value* arg, unsigned depth) const
{
    auto* compiler = compilerLLVM;
    if (compiler == nullptr || arg == nullptr || !arg->getType()->isPointerTy()) return false;
    if (PointsIntoStackFrame(arg)) return true;
    llvm::Value* base = arg->stripPointerCasts();
    while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
        base = gep->getPointerOperand()->stripPointerCasts();
    auto* inner = llvm::dyn_cast<llvm::CallBase>(base);
    if (inner == nullptr || depth > 16 || !compiler->IsAliasValue(inner))
        return false;
    auto* innerCallee = inner->getCalledFunction();
    const auto* innerSym = innerCallee != nullptr
        ? compiler->FindSymbolForFunction(innerCallee) : nullptr;
    if (innerSym == nullptr || !innerSym->IsCxx || !innerSym->ReturnType.IsAlias
        || innerSym->ReturnType.Pointer)
        return false;
    for (unsigned j = 0; j < inner->arg_size(); ++j)
        if (CxxArgumentRootedInFrame(inner->getArgOperand(j), depth + 1)) return true;
    return false;
}

void MainListener::CheckCxxReferenceAggregateReturn(
        const LLVMBackend::NamedVariable& value,
        const std::string& returnTypeName,
        antlr4::ParserRuleContext* context)
{
    auto* compiler = compilerLLVM;
    if (compiler == nullptr || context == nullptr) return;
    const std::string resolvedType = compiler->ResolveTypeAlias(returnTypeName);
    const auto topData = compiler->GetDataStructure(resolvedType);
    if (!compiler->IsForeignCxxAggregateClass(resolvedType) && topData.StructType == nullptr)
        return;

    const auto required = CollectCxxReferenceMembers(resolvedType);
    if (required.empty()) return;

    struct ObjectSlot
    {
        llvm::Value* Root = nullptr;
        std::vector<int64_t> Path;
    };
    constexpr int64_t anyIndex = std::numeric_limits<int64_t>::min();
    auto slotPath = [&](llvm::Value* storage, ObjectSlot& slot) {
        std::function<bool(llvm::Value*)> walk = [&](llvm::Value* current) {
            if (current == nullptr || !current->getType()->isPointerTy()) return false;
            current = current->stripPointerCasts();
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
            {
                if (!walk(gep->getPointerOperand())) return false;
                for (auto it = gep->idx_begin(); it != gep->idx_end(); ++it)
                {
                    auto* constant = llvm::dyn_cast<llvm::ConstantInt>(it->get());
                    slot.Path.push_back(constant == nullptr ? anyIndex
                        : constant->getSExtValue());
                }
                return true;
            }
            slot.Root = current;
            return true;
        };
        return storage != nullptr && walk(storage);
    };
    std::vector<ObjectSlot> objectSlots;
    auto addSlot = [&](llvm::Value* storage) {
        ObjectSlot slot;
        if (!slotPath(storage, slot)) return;
        if (std::none_of(objectSlots.begin(), objectSlots.end(), [&](const auto& found) {
                return found.Root == slot.Root && found.Path == slot.Path;
            }))
            objectSlots.push_back(std::move(slot));
    };
    std::unordered_set<llvm::Value*> seenValues;
    std::function<void(llvm::Value*)> collectValue = [&](llvm::Value* current) {
        if (current == nullptr) return;
        current = current->stripPointerCasts();
        if (!seenValues.insert(current).second) return;
        if (current->getType()->isPointerTy())
        {
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                collectValue(select->getTrueValue());
                collectValue(select->getFalseValue());
            }
            else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
                for (llvm::Value* incoming : phi->incoming_values()) collectValue(incoming);
            else addSlot(current);
            return;
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
            addSlot(load->getPointerOperand());
        else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
        {
            collectValue(select->getTrueValue());
            collectValue(select->getFalseValue());
        }
        else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            for (llvm::Value* incoming : phi->incoming_values()) collectValue(incoming);
        else if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(current))
        {
            collectValue(insert->getAggregateOperand());
            collectValue(insert->getInsertedValueOperand());
        }
        else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(current))
            collectValue(extract->getAggregateOperand());
    };
    collectValue(value.Storage);
    collectValue(value.Primary);

    // Only a PROVEN frame binding refuses: a live Frame fact on a slot the value reads, or a call
    // result (no slot holds it) whose call-argument rule proves one.
    std::vector<std::pair<llvm::Value*, std::vector<int64_t>>> slots;
    slots.reserve(slots.size() + objectSlots.size());
    for (auto& slot : objectSlots) slots.emplace_back(slot.Root, std::move(slot.Path));
    llvm::WeakVH primary(value.Primary != nullptr && value.Primary->getType()->isStructTy()
        ? value.Primary : nullptr);
    const auto firstMember = required.begin()->first;
    auto refuse = [this, compiler, slots, primary, firstMember, context](const CxxFactPoint& at) {
        for (const auto& [root, path] : slots)
            if (const auto* fact = CxxLiveFrameFact(root, path, at))
            {
                LogErrorContext(fact->Context != nullptr ? fact->Context : context,
                    std::format("cannot return C++ aggregate '{}': reference member '{}' "
                                "cannot bind to a local or temporary value",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{
                            .TypeName = fact->AggregateType }), fact->FieldName));
                return true;
            }
        llvm::Value* result = primary;
        if (result == nullptr || !CxxValueFrameBound(result, at, 0)) return false;
        LogErrorContext(context, std::format("cannot return C++ aggregate '{}': reference member "
                "'{}' cannot bind to a local or temporary value",
            SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = firstMember.first }),
            firstMember.second));
        return true;
    };
    const CxxFactPoint at = CurrentCxxFactPoint();
    if (refuse(at) || !InsideCxxFactLoop()) return;
    // A write later in an enclosing loop body reaches this return on the back edge.
    DeferCxxFactQuery(true, [refuse, at](bool& done) {
        done = refuse(at);
        return false;
    });
}

bool MainListener::IsUniqueOwnerType(LLVMBackend* compiler, const LLVMBackend::TypeAndValue& type)
{
    const std::string name = compiler->ResolveTypeAlias(type.TypeName);
    return !type.Pointer && !type.IsAlias
        && (compiler->IsCoreUniqueType(name) || !compiler->CxxUniquePtrPointee(name).empty());
}

// The operands a join selects from, a nested join's own operands in its place.
void MainListener::CollectJoinOperands(antlr4::ParserRuleContext* value,
                                       std::vector<CFlatParser::AssignmentExpressionContext*>& operands)
{
    auto* source = AsAssignmentExpression(value);
    auto* join = SoleJoinExpression(source);
    if (join == nullptr) return operands.push_back(source);
    CollectJoinOperands(join->Question() != nullptr
        ? static_cast<antlr4::ParserRuleContext*>(join->expression()) : join->logicalOrExpression(), operands);
    CollectJoinOperands(join->conditionalExpression(), operands);
}

// The variable an arm names, as `a` or `move a`; a return moves it out either way.
antlr4::tree::TerminalNode* MainListener::ReturnedOwnerName(antlr4::ParserRuleContext* arm)
{
    auto* move = TopLevelMoveExpression(arm);
    return BareIdentifierInExpression(move != nullptr
        ? static_cast<antlr4::tree::ParseTree*>(move->unaryExpression()) : arm);
}

// Every arm of `arm` gives up an owner: a `new`, nullptr, a move, a call returning one, and in a `return`
// also a bare owning local.
bool MainListener::ArmGivesOwnerUp(antlr4::ParserRuleContext* arm, bool returned, LLVMBackend* compiler)
{
    auto* source = AsAssignmentExpression(arm);
    if (auto* join = SoleJoinExpression(source))
    {
        // `a ?? B` tests `a` and returns it; any other left operand is joined as one owner first.
        antlr4::ParserRuleContext* first = join->Question() != nullptr
            ? static_cast<antlr4::ParserRuleContext*>(join->expression()) : join->logicalOrExpression();
        return ArmGivesOwnerUp(first, returned, compiler)
            && ArmGivesOwnerUp(join->conditionalExpression(), returned, compiler);
    }
    if (IsNullptrLiteralExpressionTree(source) || AsDirectNew(source) != nullptr) return true;
    if (auto* move = TopLevelMoveExpression(source))
    {
        if (move->unaryExpression() == nullptr) return false;
        const auto moved = EvaluateOperandTypeOnly([&]() {
            return ParseUnaryExpression(move->unaryExpression(), ResultUse::Value);
        });
        return moved.HasValue && IsUniqueOwnerType(compiler, moved.Type);
    }
    if (auto* name = returned ? ReturnedOwnerName(source) : nullptr)
    {
        const auto* local = compiler->FindLiveNamedVariable(name->getText());
        return local != nullptr && IsUniqueOwnerType(compiler, local->TypeAndValue)
            && !local->IsBorrowed && !local->IsAliasBorrow && !local->IsRangeForBorrow && !local->IsMoved
            && llvm::isa_and_nonnull<llvm::AllocaInst>(local->Storage);
    }
    if (!FieldInitializerIsSingleCall(source)) return false;
    // One verdict per statement: a nested call asks again each time an enclosing join is looked at.
    const auto key = std::make_pair(static_cast<const antlr4::ParserRuleContext*>(source),
        static_cast<const llvm::Function*>(compiler->currentFunction));
    if (const auto known = callGivesOwnerUp_.find(key); known != callGivesOwnerUp_.end()) return known->second;
    const auto call = EvaluateOperandTypeOnly([&]() { return ParseAssignmentExpressionNamed(source); });
    const bool givesUp = call.HasValue && IsUniqueOwnerType(compiler, call.Type);
    if (key.second != nullptr) callGivesOwnerUp_[key] = givesUp;
    return givesUp;
}

// The arm of a `??` that names an owner without moving it, as the source spells it, else empty.
std::string MainListener::UnmovedCoalesceOwner(antlr4::tree::ParseTree* expr)
{
    auto* join = SoleJoinExpression(expr);
    if (join == nullptr || join->QuestionQuestion() == nullptr) return {};
    std::vector<CFlatParser::AssignmentExpressionContext*> arms;
    CollectJoinOperands(join, arms);
    for (auto* source : arms)
    {
        if (IsNullptrLiteralExpressionTree(source) || AsDirectNew(source) != nullptr
            || TopLevelMoveExpression(source) != nullptr || FieldInitializerIsSingleCall(source))
            continue;
        const auto operand = EvaluateOperandTypeOnly([&]() { return ParseAssignmentExpressionNamed(source); });
        if (operand.HasValue && IsUniqueOwnerType(compilerLLVM, operand.Type)) return CollapsedSourceText(source);
    }
    return {};
}

bool MainListener::TryEmitReturnPerArm(antlr4::ParserRuleContext* errCtx,
                                       CFlatParser::AssignmentExpressionContext* expr)
{
    auto* join = SoleJoinExpression(expr);
    if (join == nullptr) return false;
    auto* compiler = Compiler(errCtx);
    const auto& returned = compiler->currentFunctionReturnTV;
    if (compiler->IsAutoReturnCaptureActive() || !IsUniqueOwnerType(compiler, returned)
        || !compiler->IsInsertBlockLive())
        return false;
    const std::string owner = compiler->ResolveTypeAlias(returned.TypeName);
    const bool nativeOwner = compiler->IsCoreUniqueType(owner);
    const std::string pointee = nativeOwner ? MangledGenericArgument(*compiler, owner)
        : compiler->CxxUniquePtrPointee(owner);
    std::vector<CFlatParser::AssignmentExpressionContext*> arms;
    CollectJoinOperands(expr, arms);
    size_t raw = 0;
    for (auto* source : arms)
    {
        auto* fresh = AsDirectNew(source);
        if (fresh != nullptr || IsNullptrLiteralExpressionTree(source)) raw++;
        if (fresh == nullptr) continue;
        std::string made;
        EvaluateOperandTypeOnly([&]() {
            auto object = ParseNewExpression(fresh);
            if (const auto* owned = compiler->FindOwnedNewTemp(object.Primary)) made = owned->TypeName;
            return object;
        });
        if (made.empty() || !NewFitsUniquePointee(made, pointee)) return false;
    }
    // C++ joins two 'std.unique_ptr' or two raw arms itself; only a mix of both has no join there.
    if (!nativeOwner && (raw == 0 || raw == arms.size())) return false;
    // `make() ?? B`: the left owner is a value to join, not a variable to test and return.
    const bool coalesce = join->QuestionQuestion() != nullptr;
    if ((coalesce && ReturnedOwnerName(join->logicalOrExpression()) == nullptr)
        || !ArmGivesOwnerUp(expr, true, compiler))
        return false;

    auto* taken = compiler->CreateBasicBlock("return_first");
    auto* other = compiler->CreateBasicBlock("return_second");
    {
        // The condition ends at a sequence point: its postfix steps and temporaries end before either arm.
        BranchPostfixScope conditionPostfix(this);
        const auto conditionTemps = compiler->MarkOwnedTemps();
        llvm::Value* condition = nullptr;
        if (coalesce)
        {
            auto* move = TopLevelMoveExpression(join->logicalOrExpression());
            auto owner = move != nullptr ? ParseUnaryExpression(move->unaryExpression())
                : ParseAssignmentExpressionNamed(AsAssignmentExpression(join->logicalOrExpression()));
            condition = NullTestOfJoinOperand(owner, join);
        }
        else
            condition = compiler->CoerceToBoolCondition(
                ConvertConditionToBool(ParseConditionOperand(join, ResultUse::Value)));
        conditionPostfix.Flush();
        compiler->FlushOwnedTempsSince(conditionTemps, nullptr);
        compiler->CreateConditionJump(condition, taken, other);
    }
    llvm::BasicBlock* last = nullptr;
    auto returnArm = [&](antlr4::ParserRuleContext* arm) {
        auto* source = AsAssignmentExpression(arm);
        EmitReturnExpression(errCtx, source, source->getText());
        last = compiler->builder->GetInsertBlock();
    };
    EmitFieldJoinBranches(join, taken, other,
        [&]() { returnArm(coalesce ? static_cast<antlr4::ParserRuleContext*>(join->logicalOrExpression())
                                   : join->expression()); },
        [&]() { returnArm(join->conditionalExpression()); });
    // Both arms returned: leave the builder where a plain `return` does, in a finished block.
    if (auto* resume = compiler->builder->GetInsertBlock(); resume->empty() && llvm::pred_empty(resume))
    {
        compiler->SwitchToBlock(last);
        resume->eraseFromParent();
    }
    return true;
}

// A load whose address is plain indexing. An `operator[]` result (`v[0][0]` on a `list<string>[]`)
// keeps the view-element flag, but its call already settled who owns the string.
static bool ReadsSlotDirectly(llvm::Value* value) {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        if (load == nullptr) return false;
        llvm::Value* address = load->getPointerOperand();
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address)) address = gep->getPointerOperand();
        return !llvm::isa<llvm::CallBase>(address);
}

void MainListener::EmitReturnExpression(antlr4::ParserRuleContext* errCtx,
                                        CFlatParser::AssignmentExpressionContext* assignExpr,
                                        const std::string& retText,
                                        bool defaultValue,
                                        CFlatParser::ReturnBraceInitializerContext* braceInitializer) {
        if (assignExpr != nullptr && braceInitializer == nullptr && TryEmitReturnPerArm(errCtx, assignExpr))
            return;
        auto* compiler = Compiler(errCtx);
        const bool autoReturnSite = compiler->IsAutoReturnCaptureActive();
        // T407: a by-value native struct return relocates the object; decided at module end.
        if (!compiler->currentFunctionReturnTV.Pointer && !compiler->currentFunctionReturnTV.IsAlias
            && !compiler->IsImmovableCFlatStruct(compiler->currentFunctionReturnTypeName))
            compiler->NoteThisClosureCopySite(compiler->currentFunctionReturnTypeName,
                                              LLVMBackend::ThisClosureCopyKind::Return);
        if (defaultValue && !compiler->currentFunctionReturnTV.Pointer
            && compiler->IsCxxRecord(compiler->currentFunctionReturnTypeName))
        {
            const auto& typeName = compiler->currentFunctionReturnTypeName;
            std::string ctorError;
            compiler->TryBindCxxImplicitDefaultCtor(typeName, ctorError);
            if (!ctorError.empty()) LogErrorContext(errCtx, ctorError);
            if (compiler->FindCxxDefaultCtor(typeName) == nullptr)
            {
                std::string ambiguityError;
                if (compiler->CxxDefaultCtorAmbiguityError(typeName, ambiguityError))
                    LogErrorContext(errCtx, ambiguityError);
                LogErrorContext(errCtx, std::format("C++ class '{}' has no default constructor cflat can call",
                    compiler->DisplayCxxClassName(typeName)));
            }
        }
        const auto returnOwnedTempMark = compiler->MarkOwnedTemps();
        // Evaluate via NV path so we can inspect bond info alongside ownership.
        LLVMBackend::NamedVariable returnNV;
        bool movedUniqueCoalesceReturn = false;
        // Thread a function<> return type into a returned lambda literal so the
        // lambda's invoker is typed from the function's declared return type
        // (`return () => {...};`) instead of defaulting to void. Mirrors the
        // declaration/argument lambda-context threading.
        // Capture the function-pointer return type BEFORE parsing the return
        // expression - lowering a returned lambda calls createFunctionBlock, which
        // overwrites currentFunctionReturnTV with the lambda's own return type.
        LLVMBackend::TypeAndValue returnFnPtrTV;
        bool encodedAliasReturnSlot = false;
        if (compiler->currentFunctionReturnTV.IsFunctionPointer)
        {
            lambdaExpectedType = compiler->currentFunctionReturnTV;
            returnFnPtrTV = compiler->currentFunctionReturnTV;
            encodedAliasReturnSlot = compiler->currentFunctionReturnTV.IsAlias
                && !compiler->currentFunctionReturnTV.Pointer;
        }
        else if (!compiler->currentFunctionReturnTV.Pointer)
        {
            if (const auto* encoded = compiler->GetEncodedClosureType(
                    compiler->currentFunctionReturnTV.TypeName))
            {
                returnFnPtrTV = *encoded;
                encodedAliasReturnSlot = compiler->currentFunctionReturnTV.IsAlias;
                if (!encodedAliasReturnSlot)
                    lambdaExpectedType = *encoded;
            }
        }
        // A std.function return type types a returned lambda the same way; the lambda then
        // converts through the function-pointer constructor like a returned function<> value.
        std::string stdFunctionReturnType;
        if (!compiler->currentFunctionReturnTV.IsFunctionPointer
            && !compiler->currentFunctionReturnTV.Pointer)
            if (const auto* signature = compiler->StdFunctionClosureSignature(
                    compiler->currentFunctionReturnTV.TypeName))
            {
                lambdaExpectedType = *signature;
                stdFunctionReturnType = compiler->currentFunctionReturnTV.TypeName;
            }
        // Inbound alloc-align channel for `return new T[n];`: a function whose return
        // type declares `alignas(_, N)` hands the allocation alignment down to a DIRECT
        // `new` in the return, exactly as a decl-init does. Indirect return shapes are
        // rejected by the check below rather than silently under-aligned.
        if (assignExpr != nullptr
            && compiler->currentFunctionReturnTV.AllocAlignValue > LLVMBackend::kDefaultNewAlign
            && AsDirectNew(assignExpr) != nullptr)
            compiler->pendingInitAllocAlign = compiler->currentFunctionReturnTV.AllocAlignValue;
        // The enclosing function's RETURN type is the context for an immediately-invoked literal
        // in the returned expression, exactly as a declarator's type is for its initializer.
        std::optional<DeclExpectedTypeScope> returnExpectedScope;
        returnExpectedScope.emplace(&declExpectedType, compiler->currentFunctionReturnTV, true);
        if (assignExpr != nullptr
            && !compiler->currentFunctionReturnTV.Pointer
            && compiler->ResolveTypeAlias(compiler->currentFunctionReturnTV.TypeName) == "string"
            && IsNullptrLiteralExpressionTree(assignExpr))
        {
            const auto* returnSymbol = compiler->currentFunction != nullptr
                ? compiler->FindSymbolForFunction(compiler->currentFunction) : nullptr;
            const std::string targetName = returnSymbol != nullptr
                ? std::string(MangledBase(returnSymbol->SourceName)) : "return";
            LogErrorContext(assignExpr, std::format(
                "cannot initialize string '{}' from nullptr", targetName));
        }
        if (assignExpr != nullptr)
            ArmArrayNewDesugar(assignExpr, compiler->currentFunctionReturnTV);
        const bool cxxSretReturn = compiler->currentFunctionAbiRecipe.hasLowering
            && compiler->currentFunctionAbiRecipe.retSlot.kind == LLVMBackend::AbiSlot::SRetReturn
            && !compiler->currentFunctionReturnTV.Pointer
            && !compiler->currentFunctionReturnTV.IsAlias
            && compiler->ReturnsViaSretAbi(compiler->currentFunctionReturnTypeName);
        llvm::Value* cxxSretDest = nullptr;
        if (cxxSretReturn && compiler->currentFunction != nullptr)
        {
            const unsigned sretIndex = compiler->SRetArgIndex(compiler->currentFunctionAbiRecipe);
            if (compiler->currentFunction->arg_size() <= sretIndex)
                LogErrorContext(errCtx, "cannot return C++ class: the hidden sret slot is missing");
            cxxSretDest = compiler->currentFunction->getArg(sretIndex);
        }
        bool cflatReturnBraceConstructed = false;
        if (braceInitializer != nullptr)
        {
            const std::string& typeName = compiler->currentFunctionReturnTypeName;
            const std::string resolvedTypeName = compiler->ResolveTypeAlias(typeName);
            const auto returnData = compiler->GetDataStructure(resolvedTypeName);
            const bool cflatRecordReturn = !compiler->currentFunctionReturnTV.Pointer
                && !compiler->currentFunctionReturnTV.ElemPointer
                && !compiler->currentFunctionReturnTV.IsAlias
                && !compiler->currentFunctionReturnTV.IsArrayView
                && returnData.StructType != nullptr && !returnData.IsUnion
                && !compiler->IsCxxRecord(resolvedTypeName)
                && !compiler->IsForeignNontrivialCxxClass(resolvedTypeName);
            const bool cxxReferenceAggregateReturn = !compiler->currentFunctionReturnTV.Pointer
                && !compiler->currentFunctionReturnTV.ElemPointer
                && !compiler->currentFunctionReturnTV.IsAlias
                && !compiler->currentFunctionReturnTV.IsArrayView
                && compiler->currentFunctionReturnTV.ConstArraySize == 0
                && compiler->currentFunctionReturnTV.Rare.get().ConstInnerDimensions.empty()
                && compiler->IsForeignCxxAggregateClass(resolvedTypeName)
                && HasForeignCxxAggregateReferenceMember(resolvedTypeName, errCtx);
            const bool cxxClassBraceReturn = !compiler->currentFunctionReturnTV.Pointer
                && !compiler->currentFunctionReturnTV.ElemPointer
                && !compiler->currentFunctionReturnTV.IsAlias
                && !compiler->currentFunctionReturnTV.IsArrayView
                && compiler->currentFunctionReturnTV.ConstArraySize == 0
                && compiler->currentFunctionReturnTV.Rare.get().ConstInnerDimensions.empty()
                && compiler->IsCxxRecord(resolvedTypeName);
            if ((!cflatRecordReturn && !cxxReferenceAggregateReturn && !cxxClassBraceReturn)
                || (cxxSretReturn && cxxSretDest == nullptr))
            {
                LogErrorContext(errCtx,
                    "a return brace initializer requires a struct or C++ aggregate return");
                return;
            }
            llvm::Type* returnType = compiler->GetType(compiler->currentFunctionReturnTV);
            llvm::Value* returnDest = cxxSretDest;
            if (!cxxSretReturn)
            {
                if (returnType == nullptr || !returnType->isStructTy())
                {
                    LogErrorContext(errCtx,
                        "a return brace initializer requires a CFlat struct return");
                    return;
                }
                returnDest = compiler->AllocaAtEntry(returnType, nullptr, "return.brace");
                compiler->builder->CreateStore(llvm::Constant::getNullValue(returnType), returnDest);
            }
            auto* fieldList = braceInitializer->initializerList();
            if (cxxClassBraceReturn)
            {
                CFlatParser::FieldInitContext* preParsedElement = nullptr;
                std::optional<LLVMBackend::NamedVariable> preParsedValue;
                bool wholeReturnCallConsumed = false;
                // An aggregate's single element initializes its first field, not the class: master's path.
                if (fieldList != nullptr && fieldList->fieldInit().size() == 1
                    && !compiler->IsForeignCxxAggregateClass(resolvedTypeName))
                {
                    auto* element = fieldList->fieldInit().front();
                    if (element->Identifier() == nullptr && element->Colon() == nullptr
                        && element->LeftBrace() == nullptr && element->initializerList() == nullptr
                        && element->assignmentExpression().size() == 1)
                    {
                        auto* postfix = SolePostfixExpressionShape(element->assignmentExpression(0));
                        auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
                        if (PostfixExpressionEndsInCall(postfix) && primary != nullptr
                            && primary->genericIdentifier() != nullptr
                            && postfix->LeftParen().size() == 1
                            && !CallReturnsOtherClassOnly(compiler, resolvedTypeName,
                                element->assignmentExpression(0), true))
                        {
                            const size_t captureMark = compiler->cxxBraceCallCaptures_.size();
                            const void* callSite = postfix->LeftParen().back();
                            LLVMBackend::NamedVariable parsed = {};
                            bool callSlotConsumed = false;
                            {
                                CxxCallArgumentScope callArgumentScope(inCxxCallArgument_, true);
                                CxxSretResultSlotScope resultSlot(compiler,
                                    compiler->IsForeignNontrivialCxxClass(resolvedTypeName)
                                        && compiler->ReturnsViaCxxSret(resolvedTypeName),
                                    callSite, returnDest, resolvedTypeName);
                                llvm::SaveAndRestore<const void*> pendingSite(
                                    compiler->pendingCxxBraceCallCaptureSite_, callSite);
                                llvm::SaveAndRestore<std::string> pendingType(
                                    compiler->pendingCxxBraceCallCaptureType_, resolvedTypeName);
                                llvm::SaveAndRestore<bool> pendingConverts(
                                    compiler->pendingCxxBraceCallCaptureConverts_, false);
                                parsed = ParseAssignmentExpressionNamed(element->assignmentExpression(0));
                                callSlotConsumed = resultSlot.Consumed();
                                llvm::Value* retTemp = compiler->lastCxxRetTemp_;
                                llvm::Value* retValue = compiler->lastCxxRetValue_;
                                if (retTemp != nullptr
                                    && (parsed.Storage == retTemp || parsed.Primary == retValue))
                                {
                                    parsed.Storage = retTemp;
                                    parsed.IsRvalue = true;
                                    parsed.IsCxxPrvalueTemp = !parsed.IsExplicitMove;
                                }
                            }
                            if (callSlotConsumed)
                                wholeReturnCallConsumed = true;
                            if (!callSlotConsumed
                                && compiler->cxxBraceCallCaptures_.size() == captureMark + 1
                                && compiler->cxxBraceCallCaptures_.back().CallSite == callSite
                                && compiler->ResolveTypeAlias(
                                    compiler->cxxBraceCallCaptures_.back().ReturnType.TypeName)
                                    == compiler->ResolveTypeAlias(resolvedTypeName))
                            {
                                auto captured = std::move(compiler->cxxBraceCallCaptures_.back());
                                compiler->cxxBraceCallCaptures_.resize(captureMark);
                                auto deferred = MakeDeferredCxxBraceCall(
                                    std::move(captured), resolvedTypeName);
                                preParsedValue.emplace(std::move(deferred));
                            }
                            else if (!callSlotConsumed)
                                preParsedValue.emplace(std::move(parsed));
                            if (!callSlotConsumed) preParsedElement = element;
                        }
                    }
                }
                if (!wholeReturnCallConsumed && !TryEmitForeignCxxAggregateBraceInit(
                        resolvedTypeName, fieldList, errCtx, returnDest, true, true,
                        nullptr, false, preParsedElement,
                        preParsedValue.has_value() ? &*preParsedValue : nullptr))
                    return;
                if (cxxSretReturn)
                    cflatReturnBraceConstructed = true;
                else
                {
                    returnNV.TypeAndValue = compiler->currentFunctionReturnTV;
                    returnNV.BaseType = returnType;
                    returnNV.Primary = compiler->builder->CreateLoad(
                        returnType, returnDest, "return.brace.value");
                    returnNV.IsRvalue = true;
                    returnNV.IsCxxPrvalueTemp = true;
                }
            }
            else
            {
            struct RejectNestedReferenceEscapeScope
            {
                bool& Flag;
                bool Previous;
                explicit RejectNestedReferenceEscapeScope(bool& flag)
                    : Flag(flag), Previous(flag) { Flag = true; }
                ~RejectNestedReferenceEscapeScope() { Flag = Previous; }
            } rejectNestedReferenceEscapeScope(rejectCxxReferenceMemberReturnBrace_);
            // Movable structs follow the declaration path (source-order field evaluation).
            const bool forceFresh = cxxSretReturn || compiler->IsImmovableCFlatStruct(resolvedTypeName);
            if (!EmitFreshBraceInitializeAggregate(returnDest, resolvedTypeName, fieldList, forceFresh))
            {
                llvm::Value* defaultResult = EmitStructDefaultInto(returnDest, resolvedTypeName);
                if (defaultResult != nullptr)
                {
                    if (compiler->IsImmovableCFlatStruct(resolvedTypeName))
                    {
                        LogErrorContext(errCtx, std::format(
                            "cannot construct immovable return type '{}' directly in its return slot",
                            SpellDiagnosticType(*compiler, compiler->currentFunctionReturnTV)));
                        return;
                    }
                    compiler->builder->CreateStore(defaultResult, returnDest);
                }
                LLVMBackend::TypeAndValue resolvedReturnTV = compiler->currentFunctionReturnTV;
                resolvedReturnTV.TypeName = resolvedTypeName;
                resolvedReturnTV.VariableName.clear();
                if (!TryEmitContainerInitializer(returnDest, resolvedReturnTV, fieldList)
                    && fieldList != nullptr && !fieldList->fieldInit().empty())
                    EmitFieldInitializer(returnDest, resolvedTypeName, fieldList, false);
            }
            if (cxxSretReturn)
                cflatReturnBraceConstructed = true;
            else
            {
                returnNV.TypeAndValue = compiler->currentFunctionReturnTV;
                returnNV.BaseType = returnType;
                returnNV.Primary = compiler->builder->CreateLoad(
                    returnType, returnDest, "return.brace.value");
                returnNV.IsRvalue = true;
                returnNV.IsOwning = compiler->IsOwningValueType(resolvedTypeName);
                if (returnNV.IsOwning) compiler->lastOwningResult = true;
            }
            }
        }
        const bool cxxReturnTernary = cxxSretReturn && assignExpr != nullptr
            && (SoleTernaryExpression(assignExpr) != nullptr || IsSoleCoalesceExpression(assignExpr));
        const bool loweredCflatReturn = cxxSretReturn
            && !compiler->IsForeignNontrivialCxxReturnClass(compiler->currentFunctionReturnTypeName);
        const bool explicitLoweredReturnMove = loweredCflatReturn && assignExpr != nullptr
            && !cxxReturnTernary && TopLevelMoveExpression(assignExpr) != nullptr;
        // A native in-place result is armed only for a sole call: an inner call of the same type
        // would take the slot. Otherwise the outermost call's temp is retargeted below.
        const bool returnSlotArmed = cxxSretReturn && assignExpr != nullptr && !cxxReturnTernary
            && !explicitLoweredReturnMove
            && (!compiler->ReturnsViaNativeSret(compiler->currentFunctionReturnTypeName)
                || FieldInitializerIsSingleCall(assignExpr));
        if (returnSlotArmed)
        {
            compiler->pendingCxxSretDest_ = cxxSretDest;
            compiler->pendingCxxSretTypeName_ = compiler->currentFunctionReturnTypeName;
            compiler->pendingCxxSretReturn_ = true;
            // `return T{..};` builds the result in place, as C++17 does.
            pendingBraceSretSite_ = SoleBraceConstruction(assignExpr);
        }
        // A C++ class return ternary initializes the result slot branch-by-branch, like a declaration.
        if (cxxReturnTernary && (!loweredCflatReturn
                || compiler->IsImmovableCFlatStruct(compiler->currentFunctionReturnTypeName)
                || compiler->IsCppStructName(compiler->currentFunctionReturnTypeName)))
        {
            compiler->pendingCxxTernaryDeclDest_ = cxxSretDest;
            compiler->pendingCxxTernaryDeclTypeName_ = compiler->currentFunctionReturnTypeName;
        }
        if (cxxSretReturn || compiler->currentFunctionReturnTV.Pointer)
        {
            // A temporary left by an EARLIER statement must not mark this operand movable, or a call result.
            compiler->lastCxxRetTemp_ = nullptr;
            compiler->lastCxxRetValue_ = nullptr;
            compiler->lastLoweredRetTemp_ = nullptr;
            compiler->lastLoweredRetValue_ = nullptr;
        }
        if (assignExpr != nullptr)
        {
            if (!cxxSretReturn && !compiler->currentFunctionReturnTV.Pointer)
                trivialCxxMoveSite_ = TopLevelMoveExpression(assignExpr);
            // Restored on scope exit, so an expect_error throw inside the operand cannot leave it set.
            struct ReturnOperandScope {
                const llvm::Function*& slot; const llvm::Function* outer;
                ~ReturnOperandScope() { slot = outer; }
            } returnOperandScope{ compiler->returnOperandFunction_, compiler->returnOperandFunction_ };
            compiler->returnOperandFunction_ = compiler->currentFunction;
            // An owned call of an earlier statement (a field default `"a" + "b"`) must not make this
            // operand look owned: `return s;` of a field would then hand out a second owner.
            compiler->lastCallReturnsOwned = false;
            compiler->lastOwningResult = false;
            returnNV = ParseAssignmentExpressionNamed(assignExpr, ResultUse::ReturnOperand);
            trivialCxxMoveSite_ = nullptr;
            // `return s` of a local a leaving closure took would hand back an emptied value.
            if (returnNV.Storage != nullptr && returnNV.FieldName.empty() && !returnNV.IsElementAccess)
                if (auto* source = compiler->FindStackVariableByStorage(returnNV.Storage);
                    source != nullptr && source->MovedByLeavingClosure && source->IsMoved)
                    LogMovedUse(assignExpr, compiler->FindVariableNameByStorage(returnNV.Storage));
            if (!compiler->currentFunctionReturnTV.IsAlias && compiler->currentFunction != nullptr
                && compiler->currentFunction->getReturnType()
                    == llvm::StructType::getTypeByName(*compiler->context, "string"))
                compiler->OwnTempReceiverView(returnNV);
            // Ruling C2: a borrowing C macro's pointer result is a plain `T*` return value.
            if ((returnNV.TypeAndValue.IsAlias || returnNV.IsAliasBorrow || returnNV.PointsToAliasBorrow)
                && !compiler->currentFunctionReturnTV.IsAlias)
                ConvertCMacroPointerValue(returnNV);
            for (const auto& lender : returnNV.RareFields.get().CxxClosureLenders)
                if (auto* source = compiler->FindStackVariableByStorage(lender.first);
                    source != nullptr && source->RareFields.get().CxxClosureLentTo.empty())
                    if (!lender.second.empty() || source->RareFields.engaged())
                        source->RareFields.mut().CxxClosureLentTo = lender.second;
            // A generic instantiation returned as a function value (`return dbl<int>;`) is bound to its
            // instance here, the way a named function value is, before the return slot is checked.
            ResolveGenericFunctionValueOperand(returnNV, assignExpr);
            // LAMRET: a probed literal's return has no declared type yet: record the operand's type and
            // skip every check and conversion against one; the real emission runs them.
            if (compiler->lambdaInferProbeFn != nullptr
                && compiler->currentFunction == compiler->lambdaInferProbeFn)
            {
                llvm::Value* value = LoadNamedVariable(returnNV);
                // A null-safe call of a void method leaves neither a value nor a type name.
                const bool isVoid = (value != nullptr && value->getType()->isVoidTy())
                    || (value == nullptr && !returnNV.TypeAndValue.Pointer
                        && (compiler->ResolveTypeAlias(returnNV.TypeAndValue.TypeName) == "void"
                            || (returnNV.TypeAndValue.TypeName.empty() && returnNV.Storage == nullptr
                                && braceInitializer == nullptr && !defaultValue)));
                LLVMBackend::TypeAndValue probed;
                // `return default;` took the stub's type: it names none of its own.
                if (defaultValue) probed.TypeName = "default";
                else if (!isVoid) probed = ProbedReturnType(returnNV, value, assignExpr);
                const ProbedOwners owners = isVoid ? ProbedOwners{} : ProbedValueOwners(value);
                lambdaReturnProbe_->Sites.push_back({ errCtx, probed, isVoid, owners.Fresh && owners.Borrowed });
                ProcessPlusPlus();
                compiler->CreateReturnCall(nullptr);
                return;
            }
            // Plan converting-constructors.md phase 2: a native `return u;` is `return T(u);`.
            if (braceInitializer == nullptr && !defaultValue)
                compiler->ConvertThroughNativeConvertingCtor(returnNV,
                    compiler->currentFunctionReturnTV, /*cxxValueClass*/ false,
                    assignExpr->getText());
            if (braceInitializer == nullptr && !defaultValue
                && !compiler->currentFunctionReturnTV.Pointer
                && !compiler->currentFunctionReturnTV.ElemPointer
                && !compiler->currentFunctionReturnTV.IsAlias
                && !compiler->currentFunctionReturnTV.IsArrayView)
                CheckCxxReferenceAggregateReturn(
                    returnNV, compiler->currentFunctionReturnTypeName, errCtx);
            const auto& returnType = compiler->currentFunctionReturnTV;
            const bool uniqueReturnDestination = compiler->IsCoreUniqueType(returnType.TypeName)
                || (returnType.Pointer && returnType.IsUnique && !returnType.ElemPointer);
            const auto* movedReturnJoin = compiler->FindUniqueFieldReadJoin(returnNV.Primary);
            movedUniqueCoalesceReturn = uniqueReturnDestination
                && returnNV.IsExplicitMove && TopLevelMoveExpression(assignExpr) != nullptr
                && compiler->FindNullCoalesceJoin(returnNV.Primary) != nullptr
                && movedReturnJoin != nullptr && JoinArmsAllOwningUnique(*movedReturnJoin);
            if (movedUniqueCoalesceReturn)
                compiler->MarkNullCoalesceJoinMovedOut(returnNV.Primary);
            if (uniqueReturnDestination && returnNV.IsExplicitMove
                && compiler->MoveSourceIsAddressBorrow(returnNV))
                compiler->LogBorrowedMoveSlotError();
            GuardRawPointerIntoOwningTempField(returnNV, compiler->currentFunctionReturnTV,
                true, compiler->currentFunctionReturnTV.IsAlias, "return value", errCtx);
            // UNIQRAW: an owning call result returned as a raw pointer is freed by no one once the frame ends.
            const auto& rawReturn = compiler->currentFunctionReturnTV;
            // `unique T*` on a C++ class is std::unique_ptr<T>: its call result sits in a C++ temporary.
            const bool cxxUniqueTemporary = compiler->lastCxxRetTemp_ != nullptr && assignExpr != nullptr
                && ((returnNV.Primary != nullptr && returnNV.Primary == compiler->lastCxxRetValue_)
                    || returnNV.Storage == compiler->lastCxxRetTemp_)
                && !returnNV.TypeAndValue.Pointer
                && !compiler->CxxUniquePtrPointee(returnNV.TypeAndValue.TypeName).empty();
            if (assignExpr != nullptr && braceInitializer == nullptr && !defaultValue
                && rawReturn.Pointer && !rawReturn.IsUnique && !rawReturn.IsMove
                && !rawReturn.IsArrayView
                && (returnNV.Storage == nullptr || cxxUniqueTemporary)
                && !returnNV.IsExplicitMove && !returnNV.TypeAndValue.IsMove
                && (returnNV.TernaryOwnedCallArms != 0
                    || (returnNV.Primary != nullptr && compiler->ValueIsUniqueCallResult(returnNV.Primary))
                    || cxxUniqueTemporary))
            {
                const auto* rawReturnSymbol = compiler->currentFunction != nullptr
                    ? compiler->FindSymbolForFunction(compiler->currentFunction) : nullptr;
                std::string rawReturnFn = rawReturnSymbol != nullptr
                    ? std::string(MangledBase(rawReturnSymbol->SourceName)) : "this function";
                if (rawReturnFn.starts_with("__lambda")) rawReturnFn = "this lambda";
                // The const of `const T*` is part of the declared type the text asks to change.
                const std::string rawReturnType = rawReturn.ConstMask != 0
                    ? SpellTypeForSymbolDump(*compiler, rawReturn) : SpellDiagnosticType(*compiler, rawReturn);
                if (rawReturn.IsAlias)
                    LogErrorContext(errCtx, std::format(
                        "cannot return an 'alias' value from the result of this call in '{}' - the object "
                        "is freed when the function returns, leaving the borrow dangling. Declare the "
                        "return type 'unique {}' so the caller owns the result",
                        rawReturnFn, rawReturnType));
                else if (cxxUniqueTemporary)   // `return mk().release();` is refused on a C++ class
                    LogErrorContext(errCtx, std::format(
                        "cannot return the result of this call from '{}' as raw pointer '{}' - nothing frees "
                        "it. Declare the return type 'unique {}'",
                        rawReturnFn, rawReturnType, rawReturnType));
                else
                    LogErrorContext(errCtx, std::format(
                        "cannot return the result of this call from '{}' as raw pointer '{}' - nothing frees "
                        "it. Declare the return type 'unique {}', or call '.release()' on the result to "
                        "return the raw pointer",
                        rawReturnFn, rawReturnType, rawReturnType));
            }
            // SINKOWN A5: an implicit `return gv;` of a global or static owner consumes storage that
            // outlives the frame; `return move gv;` is the explicit form and stays legal.
            if (uniqueReturnDestination && !returnType.IsAlias)
                RejectImplicitConsumeOfOutlivingOwner(compiler, returnNV, false, errCtx);
            // A returned function-pointer VALUE must match the declared return slot (variadic-ness and bind rule).
            const auto* encodedReturnSource = returnNV.TypeAndValue.Pointer
                ? nullptr : compiler->GetEncodedClosureType(returnNV.TypeAndValue.TypeName);
            const bool returnIsNamedFunction =
                llvm::isa_and_nonnull<llvm::Function>(returnNV.Primary);
            if (returnFnPtrTV.IsFunctionPointer
                && (returnNV.TypeAndValue.IsFunctionPointer || encodedReturnSource != nullptr
                    || returnIsNamedFunction))
            {
                if (std::string why = compiler->FuncPtrValueOwnershipReason(
                        returnNV, returnFnPtrTV, !returnIsNamedFunction); !why.empty())
                    LogErrorContext(errCtx, std::format(
                        "incompatible function pointer return: {}", why));
                if (!returnIsNamedFunction || returnNV.TypeAndValue.IsFunctionPointer
                    || encodedReturnSource != nullptr)
                {
                    if (!encodedAliasReturnSlot
                        && compiler->ClosureValueCanAdaptToSlot(returnNV, returnFnPtrTV))
                        compiler->AdaptClosureValueToSlot(
                            LoadNamedVariable(returnNV), returnNV, returnFnPtrTV);
                    if (std::string why = compiler->DescribeFuncPtrValueMismatch(
                            returnFnPtrTV, returnNV); !why.empty())
                        LogErrorContext(errCtx, why);
                    else if (std::string constWhy = compiler->DescribeFuncPtrConstMismatch(returnFnPtrTV,
                            returnNV, LLVMBackend::FuncPtrConstRole::Return); !constWhy.empty())
                        LogErrorContext(errCtx, constWhy);
                }
            }
            // [immovable] C++ record: C++17 elision builds a fresh prvalue in the sret slot, so only a place
            // operand (variable, field, element, deref) is refused; a fresh one stays legal.
            if (compiler->IsImmovableCFlatStruct(compiler->currentFunctionReturnTypeName)
                && !compiler->currentFunctionReturnTV.Pointer && !compiler->currentFunctionReturnTV.IsAlias
                && !defaultValue && braceInitializer == nullptr && !returnNV.TypeAndValue.Pointer
                && (returnNV.IsExplicitMove || !compiler->IsImmovableFreshOperand(returnNV)))
            {
                LogErrorContext(errCtx, std::format(
                    "cannot return a value of [immovable] type '{}' by value - the value would be moved "
                    "out of its construction site (return a pointer, or construct it in the caller)",
                    SpellDiagnosticType(*compiler, compiler->currentFunctionReturnTV)));
                return;
            }
            if (cxxSretReturn && compiler->IsCxxRecord(compiler->currentFunctionReturnTypeName)
                && !compiler->currentFunctionReturnTV.Pointer && !compiler->currentFunctionReturnTV.IsAlias
                && !returnNV.TypeAndValue.Pointer && compiler->IsImmovableType(compiler->currentFunctionReturnTypeName)
                && (returnNV.IsExplicitMove || !compiler->IsImmovableFreshOperand(returnNV)))
            {
                LogErrorContext(errCtx, std::format(
                    "cannot return a place of [immovable] type '{}' by value - returning it would move the "
                    "value out of its owner (return a pointer, or construct the value in the return statement)",
                    SpellDiagnosticType(*compiler, compiler->currentFunctionReturnTV)));
                return;
            }
            // `return std.move(x)` of a trivially copyable C++ class returned in registers: the
            // referent's bytes (the trivial pick), or a temporary built by clang's pick.
            const bool ternaryTrivialXvalue = SoleTernaryExpression(assignExpr) != nullptr
                && returnNV.IsExplicitMove && returnNV.Storage != nullptr
                && compiler->IsCxxTriviallyCopyableRecord(returnNV.TypeAndValue.TypeName);
            if (!cxxSretReturn && !compiler->currentFunctionReturnTV.Pointer
                && (compiler->IsCxxRvalueRefClassResult(returnNV) || ternaryTrivialXvalue)
                && returnNV.TypeAndValue.TypeName == compiler->currentFunctionReturnTypeName
                && !compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName))
            {
                const std::string tn = returnNV.TypeAndValue.TypeName;
                const bool constSource = returnNV.TypeAndValue.CxxConstRef();
                llvm::Type* recordType = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = tn });
                llvm::Value* source = ternaryTrivialXvalue ? returnNV.Storage : returnNV.Primary;
                if (recordType != nullptr && ternaryTrivialXvalue
                    && compiler->CxxExplicitMoveNeedsTransfer(tn, constSource, false))
                {
                    auto* temp = compiler->AllocaAtEntry(recordType, nullptr, "cxx.xvalue.ret",
                        compiler->module->getDataLayout().getABITypeAlign(recordType).value());
                    std::string refusal;
                    if (!compiler->EmitCxxExplicitMoveTransfer(tn, temp, source, constSource,
                            false, assignExpr->getText(), refusal))
                        LogErrorContext(assignExpr, refusal);
                    source = temp;
                }
                else if (recordType != nullptr
                    && compiler->CxxTrivialMoveNeedsTransfer(tn, constSource, false))
                {
                    auto* temp = compiler->AllocaAtEntry(recordType, nullptr, "cxx.xvalue.ret",
                        compiler->module->getDataLayout().getABITypeAlign(recordType).value());
                    std::string refusal;
                    if (!compiler->EmitCxxXvalueTransfer(tn, temp, source, constSource, false, refusal))
                        LogErrorContext(assignExpr, refusal);
                    source = temp;
                }
                if (recordType != nullptr)
                {
                    LLVMBackend::NamedVariable value;
                    value.TypeAndValue.TypeName = tn;
                    value.Primary = compiler->builder->CreateLoad(recordType, source);
                    value.BaseType = recordType;
                    value.IsRvalue = true;
                    returnNV = std::move(value);
                }
            }
            if (!stdFunctionReturnType.empty())
            {
                compiler->LowerNonCapturingClosureForCxx(
                    returnNV, compiler->StdFunctionClosureSignature(stdFunctionReturnType));
                if (std::string refusal = compiler->CxxClosureArgumentRefusal(
                        returnNV, compiler->DisplayCxxClassName(stdFunctionReturnType),
                        compiler->StdFunctionClosureSignature(stdFunctionReturnType));
                    !refusal.empty())
                    LogErrorContext(assignExpr, refusal);
            }
        }
        else if (defaultValue)
        {
            // `return default;` - the same emitter `T x = default;` and a `default` ternary arm
            // use, so a struct runs its field initializers instead of being zero-filled.
            LLVMBackend::DeclTypeAndValue dtv;
            static_cast<LLVMBackend::TypeAndValue&>(dtv) = compiler->currentFunctionReturnTV;
            returnNV.TypeAndValue = compiler->currentFunctionReturnTV;
            if (!cxxSretReturn)
                returnNV.Primary = GenerateDefaultValue(dtv);
        }
        auto* returnStorageGep = llvm::dyn_cast_or_null<llvm::GEPOperator>(returnNV.Storage);
        const bool isNamedPointerSource = !returnNV.CallerName.empty()
            && returnNV.CallerName != "this";
        const bool returnIsPointerDeref = returnStorageGep == nullptr && isNamedPointerSource;
        const bool returnIsPointerIndex = isNamedPointerSource
            && returnNV.FieldName.empty() && returnNV.IsElementAccess && !returnNV.IsViewElement
            && returnStorageGep != nullptr
            && returnStorageGep->getNumIndices() == 1
            && returnStorageGep->getSourceElementType()->isStructTy();
        // `return *this` reads the receiver, a borrow like `*o`: a non-copyable owner is refused
        // (ruled 2026-10-01); a copyable one keeps the copy() arm below.
        const bool returnIsThisDeref = returnStorageGep == nullptr
            && returnNV.CallerName == "this" && returnNV.FieldName.empty()
            && !compiler->IsCopyableType(returnNV.TypeAndValue.TypeName);
        const bool returnReadsPointerPointee = returnIsPointerDeref || returnIsPointerIndex
            || returnIsThisDeref;
        // A GEP chain ending at a LoadInst reached the struct through a pointer (`this->f`, `f`, `p->f`):
        // a borrow. An owned local (`s.f`) ends at its alloca, a global at its GlobalVariable.
        bool returnReadsBorrowedField = false;
        if (returnStorageGep != nullptr
            && (!returnNV.FieldName.empty() || returnStorageGep->getNumIndices() == 2))
        {
            llvm::Value* chainRoot = returnStorageGep;
            while (auto* chainGep = llvm::dyn_cast<llvm::GEPOperator>(chainRoot))
                chainRoot = chainGep->getPointerOperand();
            returnReadsBorrowedField = llvm::isa<llvm::LoadInst>(chainRoot);
        }
        const bool returnCxxBorrowedField = returnReadsBorrowedField
            && (compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
                || compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName))
            && !compiler->IsCopyableType(returnNV.TypeAndValue.TypeName);
        bool borrowedReturnRefused = false;
        if (!defaultValue && assignExpr != nullptr
            && returnNV.Storage != nullptr
            && !compiler->currentFunctionReturnTV.IsAlias
            && !returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.IsMove
            && compiler->ReturnTakesOwnerOf(returnNV.TypeAndValue.TypeName)
            && compiler->IsDataStructure(returnNV.TypeAndValue.TypeName)
            // A non-copyable C++ class (every [cpp] struct: its mirror deletes the copy ctor) read
            // through a pointer, `*this`, or a field of a borrowed root is refused, never moved
            // out of the pointee (T169, T173).
            && ((!compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
                    && !compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName))
                || ((returnReadsPointerPointee || returnReadsBorrowedField)
                    && !compiler->IsCopyableType(returnNV.TypeAndValue.TypeName)))
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName)
            // Field / fixed-array GEPs of an owned root keep their copy-or-move arm below. A
            // one-index GEP over a struct pointer is `a[0]`, still a borrowed pointer read.
            && (returnReadsPointerPointee || returnCxxBorrowedField)
            // An explicit `return move this->f;` of a C++ class field is the sanctioned transfer (m10
            // ruling 4); a foreign class move result carries no IsMove flag, so test the syntax.
            && !((compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
                    || compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName))
                && TopLevelMoveExpression(assignExpr) != nullptr)
            && ReturnSourceIsIndirectOwningLvalue(returnNV, returnNV.Primary))
        {
            borrowedReturnRefused = true;
            const bool cxxPointee = compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
                || compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName);
            LogErrorContext(errCtx, cxxPointee
                ? std::format(
                    "cannot copy C++ class '{}' into the return slot: its copy constructor is deleted "
                    "- the source is borrowed through a pointer; return a pointer, or use "
                    "'return move {};' to transfer it",
                    compiler->DisplayCxxClassName(returnNV.TypeAndValue.TypeName), retText)
                : std::format(
                    "cannot return owning struct '{}' through pointer; use 'return move {};' "
                    "to transfer it, or copy the value before returning",
                    SpellType(*compiler, returnNV.TypeAndValue), retText));
        }
        // `return src;` of a trivially copyable C++ class: a local or by-value parameter is an xvalue
        // first (C++20 implicit move), anything else copies; clang requires a usable constructor.
        if (!borrowedReturnRefused && !defaultValue && assignExpr != nullptr
            && ((returnNV.Storage != nullptr && !returnNV.IsRvalue) || returnNV.IsExplicitMove)
            && !compiler->currentFunctionReturnTV.IsAlias
            && !compiler->currentFunctionReturnTV.Pointer
            && !returnNV.TypeAndValue.Pointer && (!returnNV.TypeAndValue.IsMove || returnNV.IsExplicitMove)
            && compiler->ResolveTypeAlias(returnNV.TypeAndValue.TypeName)
                == compiler->ResolveTypeAlias(compiler->currentFunctionReturnTypeName))
        {
            // `return move x;` and a consumed last use move-construct the slot, as an implicit move does.
            // A native NRVO local lives in the hidden result slot: still a local.
            const auto* resultSlot = llvm::dyn_cast<llvm::Argument>(returnNV.Storage);
            const bool implicitMove = returnNV.IsExplicitMove || returnNV.UncopyableStructLastUse
                || ((llvm::isa<llvm::AllocaInst>(returnNV.Storage)
                        || (resultSlot != nullptr && resultSlot->hasStructRetAttr()))
                    && returnNV.FieldName.empty() && !returnNV.IsElementAccess);
            using Fault = LLVMBackend::CxxCopyCtorFault;
            const Fault fault = compiler->CxxTrivialCopyCtorRefusal(
                returnNV.TypeAndValue.TypeName,
                !implicitMove && compiler->CxxConstReceiverKind(returnNV) != 0, implicitMove);
            const std::string shown = compiler->DisplayCxxClassName(returnNV.TypeAndValue.TypeName);
            if (fault == Fault::CopyDeleted)
                LogErrorContext(errCtx, compiler->LocalizeMessage(
                    "cannot copy C++ class '{}' into the return slot: its copy constructor is deleted",
                    { shown }));
            else if (fault == Fault::CopyInaccessible)
                LogErrorContext(errCtx, compiler->LocalizeMessage(
                    "cannot copy C++ class '{}' into the return slot: its copy constructor is not "
                    "accessible",
                    { shown }));
            else if (fault == Fault::MoveDeleted)
                LogErrorContext(errCtx, compiler->LocalizeMessage(
                    "cannot copy C++ class '{}' into the return slot: its move constructor is deleted",
                    { shown }));
            else if (fault == Fault::MoveInaccessible)
                LogErrorContext(errCtx, compiler->LocalizeMessage(
                    "cannot copy C++ class '{}' into the return slot: its move constructor is not "
                    "accessible",
                    { shown }));
            // An explicit constructor, or a CFlat struct whose member-wise copy is deleted.
            else if (std::string why = compiler->CxxCopyInitRefusal(returnNV.TypeAndValue.TypeName,
                         !implicitMove && compiler->CxxConstReceiverKind(returnNV) != 0, implicitMove,
                         LLVMBackend::CxxCopyInitSite::ReturnSlot);
                     !why.empty())
                LogCopyInitRefusalContext(compiler, errCtx, why);
        }
        if (!defaultValue
            && (compiler->currentFunctionReturnTV.TypeName == "string"
                || compiler->currentFunctionReturnTV.TypeName == "string_view")
            && !compiler->currentFunctionReturnTV.Pointer
            && RejectStackCharBufferEscape(returnNV, errCtx))
            return;
        /*
         * `C f() { return new T[n]; }` converts an unnamed raw array result through C's converting
         * constructor, as the spelled `return C(new T[n]);` does: straight into the sret slot, or
         * into a temporary whose value returns in registers. Any other shape keeps the rules below.
         */
        if (!defaultValue && returnNV.Storage == nullptr && returnNV.TypeAndValue.IsArrayView
            && returnNV.TypeAndValue.Pointer && !compiler->currentFunctionReturnTV.Pointer
            && compiler->IsCxxRecord(compiler->currentFunctionReturnTypeName)
            && compiler->IsRawArrayResult(returnNV.Primary))
        {
            const std::string retType = compiler->currentFunctionReturnTypeName;
            llvm::Value* slot = cxxSretReturn ? cxxSretDest : nullptr;
            LLVMBackend::TypeAndValue classType;
            classType.TypeName = retType;
            if (slot == nullptr)
                slot = compiler->AllocaAtEntry(compiler->GetType(classType), nullptr,
                                               "cxx.return.raw");
            std::string refusal;
            LLVMBackend::NamedVariable source = returnNV;
            switch (compiler->ConvertThroughCxxConvertingCtor(source, retType, slot, refusal,
                    /*directInit*/ false, /*allowScalarNarrowing*/ true))
            {
            case LLVMBackend::CxxConvertingCtorResult::Converted:
                if (cxxSretReturn)
                {
                    ProcessPlusPlus();
                    compiler->FlushOwnedTemps();
                    compiler->CreateReturnCall(nullptr);
                    return;
                }
                returnNV = LLVMBackend::NamedVariable{};
                returnNV.TypeAndValue = classType;
                returnNV.BaseType = compiler->GetType(classType);
                returnNV.Primary = compiler->CreateLoad(returnNV.BaseType, slot);
                returnNV.IsRvalue = true;
                break;
            case LLVMBackend::CxxConvertingCtorResult::Refused:
                LogErrorContext(errCtx, refusal);
                return;
            default:
                break;
            }
        }
        llvm::Type* returnSourceType = returnNV.Primary != nullptr
            ? returnNV.Primary->getType() : returnNV.BaseType != nullptr
                ? returnNV.BaseType : returnNV.Storage != nullptr
                    ? compiler->GetType(returnNV.TypeAndValue) : nullptr;
        if (!defaultValue && assignExpr != nullptr
            && !compiler->currentFunctionReturnTV.Pointer
            && compiler->IsCxxRecord(compiler->currentFunctionReturnTypeName)
            && !returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.ElemPointer
            && !compiler->ResolveEnumTypeName(returnNV.TypeAndValue.TypeName).empty()
            && returnSourceType != nullptr
            && (returnSourceType->isIntegerTy() || returnSourceType->isFloatingPointTy()))
        {
            const std::string retType = compiler->currentFunctionReturnTypeName;
            LLVMBackend::TypeAndValue classType;
            classType.TypeName = retType;
            llvm::Value* slot = cxxSretReturn ? cxxSretDest : nullptr;
            if (slot == nullptr)
                slot = compiler->AllocaAtEntry(compiler->GetType(classType), nullptr,
                                               "cxx.return.enum");
            std::string refusal;
            LLVMBackend::NamedVariable source = returnNV;
            source.TypeAndValue.VariableName.clear();
            if (source.Primary == nullptr && source.Storage != nullptr)
                source.Primary = compiler->LoadArgStorage(source);
            std::string wrapperName;
            const bool requested = compiler->RequestCxxVariadicConstructor(
                retType, { source }, wrapperName, refusal, /*copyInit*/ true);
            if (requested)
            {
                LLVMBackend::NamedVariable built;
                compiler->ConstructThroughCxxCtorWrapper(
                    built, source, retType, wrapperName, slot);
                if (cxxSretReturn)
                {
                    ProcessPlusPlus();
                    compiler->FlushOwnedTemps();
                    compiler->CreateReturnCall(nullptr);
                    return;
                }
                returnNV = LLVMBackend::NamedVariable{};
                returnNV.TypeAndValue = classType;
                returnNV.BaseType = compiler->GetType(classType);
                returnNV.Primary = compiler->CreateLoad(returnNV.BaseType, slot);
                returnNV.IsRvalue = true;
            }
            else if (!refusal.empty())
            {
                LogErrorContext(errCtx, refusal);
                return;
            }
        }
        // A native slot counts only when armed; a pointer operand (`return new T()`) consumed
        // some other armed slot, never this one.
        const bool cxxReturnCallConstructed = cxxSretReturn && !defaultValue && !cxxReturnTernary
            && !explicitLoweredReturnMove && compiler->pendingCxxSretDest_ == nullptr
            && (!compiler->ReturnsViaNativeSret(compiler->currentFunctionReturnTypeName)
                || (returnSlotArmed && !returnNV.TypeAndValue.Pointer));
        const bool cxxReturnTernaryConstructed = cxxReturnTernary
            && compiler->pendingCxxTernaryDeclConsumed_;
        const bool cxxReturnTernaryFailed = cxxReturnTernary
            && compiler->pendingCxxTernaryDeclFailed_;
        compiler->pendingCxxSretDest_ = nullptr;
        compiler->pendingCxxSretTypeName_.clear();
        compiler->pendingCxxSretReturn_ = false;
        pendingBraceSretSite_ = nullptr;
        compiler->pendingCxxTernaryDeclDest_ = nullptr;
        compiler->pendingCxxTernaryDeclTypeName_.clear();
        compiler->pendingCxxTernaryDeclConsumed_ = false;
        compiler->pendingCxxTernaryDeclFailed_ = false;
        returnExpectedScope.reset();
        arrayNewDesugarCtx = nullptr;
        compiler->pendingInitAllocAlign = 0;  // one-shot
        lambdaExpectedType = {};

        /*
         * A classified CFlat struct (a C++ field that is not trivially relocatable) returns through
         * sret. A call or `default` builds straight into the slot; a named local is moved field by
         * field (C++ move constructors for the C++ fields); its husk then destroys only the moved-from
         * C++ fields, never the user destructor (the value went to the caller). Every other shape keeps the by-value path below, which stores
         * the value into the slot (plan cflat-struct-nontrivial-cxx-fields phase 3).
         */
        bool loweredValueReturn = false;
        if (cxxSretReturn
            && !compiler->IsForeignNontrivialCxxReturnClass(compiler->currentFunctionReturnTypeName))
        {
            const std::string returnTypeName = compiler->currentFunctionReturnTypeName;
            auto finishLoweredReturn = [&]() {
                ProcessPlusPlus();
                compiler->FlushOwnedTemps();
                compiler->CreateReturnCall(nullptr);
                // A native result built in the slot keeps the frame-field return check.
                if (compiler->ReturnsViaNativeSret(returnTypeName))
                {
                    auto slotNV = returnNV;
                    if (slotNV.TypeAndValue.TypeName.empty())
                        slotNV.TypeAndValue = compiler->currentFunctionReturnTV;
                    slotNV.Storage = cxxSretDest;
                    RecordReturnedStructFrameCandidate(compiler, errCtx, slotNV);
                }
            };
            if (cxxReturnCallConstructed || cxxReturnTernaryConstructed || cflatReturnBraceConstructed)
            {
                finishLoweredReturn();
                return;
            }
            // The operand IS a classified call result (a ternary of calls shares one slot):
            // the calls build straight into the return slot instead.
            // A parenthesized operand names the join temp as its storage: the same retarget as the bare form.
            if (!defaultValue && !explicitLoweredReturnMove
                && ((!returnNV.IsExplicitMove && !returnNV.TypeAndValue.IsMove)
                    || (loweredCflatReturn && cxxReturnTernary))
                && returnNV.Primary != nullptr
                && (returnNV.Storage == nullptr || returnNV.Storage == compiler->lastLoweredRetTemp_)
                && returnNV.Primary == compiler->lastLoweredRetValue_)
                if (auto* temp = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                        compiler->lastLoweredRetTemp_);
                    temp != nullptr && cxxSretDest != nullptr
                    && temp->getAllocatedType() == returnNV.Primary->getType())
                {
                    temp->replaceAllUsesWith(cxxSretDest);
                    temp->eraseFromParent();
                    compiler->lastLoweredRetTemp_ = nullptr;
                    compiler->lastLoweredRetValue_ = nullptr;
                    finishLoweredReturn();
                    return;
                }
            // `return c ? T(1) : T(2)`: the join's owned arm temps become the return slot.
            if (!defaultValue && returnNV.IsRvalue && cxxSretDest != nullptr
                && returnNV.Primary != nullptr && !returnNV.TypeAndValue.Pointer
                && returnNV.TypeAndValue.TypeName == returnTypeName
                && compiler->BuildJoinedOwnedTempsInPlace(returnNV.Storage, cxxSretDest,
                    returnNV.Primary->getType()))
            {
                finishLoweredReturn();
                return;
            }
            if (defaultValue)
            {
                LLVMBackend::DeclTypeAndValue dtv;
                static_cast<LLVMBackend::TypeAndValue&>(dtv) = compiler->currentFunctionReturnTV;
                compiler->pendingCxxSretDest_ = cxxSretDest;
                compiler->pendingCxxSretTypeName_ = returnTypeName;
                returnNV.Primary = GenerateDefaultValue(dtv);
                const bool built = compiler->pendingCxxSretDest_ == nullptr;
                compiler->pendingCxxSretDest_ = nullptr;
                compiler->pendingCxxSretTypeName_.clear();
                if (built)
                {
                    finishLoweredReturn();
                    return;
                }
            }

            /*
             * A native in-place type builds only prvalues in the slot (above) and NRVO locals.
             * Every other operand (a local, parameter, `move x`, field) keeps the by-value
             * return, stored into the slot, so its moved-from cleanup stays as before.
             */
            const bool nativeSretReturn = compiler->ReturnsViaNativeSret(returnTypeName);
            if (!nativeSretReturn && explicitLoweredReturnMove && returnNV.Primary != nullptr
                && !returnNV.TypeAndValue.Pointer
                && returnNV.TypeAndValue.TypeName == returnTypeName)
                if (auto* sourceSlot = compiler->LoweredSretTempOf(returnNV.Primary,
                        compiler->GetDataStructureType(returnTypeName)))
                {
                    auto sourceNV = returnNV;
                    sourceNV.Storage = sourceSlot;
                    sourceNV.TypeAndValue.IsMove = true;
                    sourceNV.IsExplicitMove = true;
                    sourceNV.IsRvalue = true;
                    if (EmitLoweredValueIntoSlot(compiler, returnTypeName, cxxSretDest,
                            sourceNV, returnNV.Primary, errCtx, "into the return slot"))
                    {
                        finishLoweredReturn();
                        return;
                    }
                }

            // A local or by-value parameter owns addressable storage. Parameters are moved too:
            // the callee then destroys the moved-from parameter after filling the return slot.
            bool namedLocal = false;
            llvm::Value* localStorage = nullptr;
            // `return move a;` concatenates to the text "movea"; it never names a local here.
            std::string returnedLocalName = TopLevelMoveExpression(assignExpr) != nullptr ? std::string{} : retText;
            while (returnedLocalName.size() >= 2 && returnedLocalName.front() == '('
                   && returnedLocalName.back() == ')')
                returnedLocalName = returnedLocalName.substr(1, returnedLocalName.size() - 2);
            if (!defaultValue && !nativeSretReturn && IsBareIdentifierText(returnedLocalName))
            {
                for (const auto& frame : std::ranges::reverse_view(compiler->stackNamedVariable))
                {
                    if (auto it = frame.functionArgument.find(returnedLocalName);
                        it != frame.functionArgument.end())
                    {
                        namedLocal = !it->second.TypeAndValue.Pointer
                            && it->second.TypeAndValue.TypeName == returnTypeName
                            && it->second.Storage != nullptr;
                        localStorage = it->second.Storage;
                        break;
                    }
                    if (auto it = frame.namedVariable.find(returnedLocalName);
                        it != frame.namedVariable.end())
                    {
                        namedLocal = !it->second.TypeAndValue.Pointer
                            && it->second.TypeAndValue.TypeName == returnTypeName
                            && llvm::isa_and_nonnull<llvm::AllocaInst>(it->second.Storage);
                        localStorage = it->second.Storage;
                        break;
                    }
                }
            }
            auto finishReturnedLocal = [&](llvm::Value* storage) {
                llvm::Value* prevSkip = compiler->returnedStructDtorSkipAlloca;
                llvm::Value* prevShellStorage = compiler->returnedStructDtorShellAlloca;
                llvm::Function* prevShell = compiler->returnedStructDtorShellFunction;
                // The return slot owns the transferred value; source cleanup destroys only its C++ fields.
                compiler->returnedStructDtorSkipAlloca = storage;
                compiler->returnedStructDtorShellAlloca = storage;
                compiler->returnedStructDtorShellFunction =
                    compiler->GetOrCreateMovedFromShellDestructor(returnTypeName);
                finishLoweredReturn();
                compiler->returnedStructDtorSkipAlloca = prevSkip;
                compiler->returnedStructDtorShellAlloca = prevShellStorage;
                compiler->returnedStructDtorShellFunction = prevShell;
            };
            auto* structType = compiler->GetDataStructureType(returnTypeName);
            auto& nrvo = namedReturnElision_;
            // Identity, not text: the returned operand's storage IS the candidate's sret storage.
            const bool nrvoReturn = !defaultValue && nrvo.function == compiler->currentFunction
                && nrvo.sretStorage != nullptr && nrvo.sretStorage == cxxSretDest
                && returnNV.Storage == nrvo.sretStorage
                && returnNV.TypeAndValue.TypeName == returnTypeName
                && !returnNV.TypeAndValue.Pointer;
            // A native NRVO local IS the slot: the by-value path below stores it onto itself and
            // runs every return check (frame fields, alias, borrows) on it.
            if (nrvoReturn && !nativeSretReturn)
            {
                llvm::Value* previousSkip = compiler->returnedStructDtorSkipAlloca;
                compiler->returnedStructDtorSkipAlloca = nrvo.sretStorage;
                finishLoweredReturn();
                compiler->returnedStructDtorSkipAlloca = previousSkip;
                return;
            }
            if (namedLocal && structType != nullptr)
            {
                compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                if (compiler->EmitLoweredMemberwiseMove(returnTypeName, structType, cxxSretDest,
                                                        localStorage, "into the return slot"))
                {
                    // A returned local or parameter keeps only its moved-from C++ shell cleanup.
                    finishReturnedLocal(localStorage);
                    return;
                }
            }
            if (!defaultValue && !namedLocal && !nativeSretReturn && structType != nullptr
                && returnNV.Storage != nullptr && !returnNV.TypeAndValue.Pointer
                && returnNV.TypeAndValue.TypeName == returnTypeName)
            {
                compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                const bool returnPrvalueSubobject = returnNV.IsRvalue
                    && compiler->IsFieldOfOwnedStructTemp(returnNV.Storage, returnNV.Primary);
                const bool emitted = returnPrvalueSubobject
                    ? compiler->EmitLoweredMemberwiseMove(returnTypeName, structType, cxxSretDest,
                                                          returnNV.Storage, "into the return slot")
                    : compiler->EmitLoweredMemberwiseCopy(returnTypeName, structType, cxxSretDest,
                                                          returnNV.Storage, "into the return slot");
                if (emitted)
                {
                    finishLoweredReturn();
                    return;
                }
            }
            // `return move x;`: the move zeroed x after loading it. Put the bytes back, move the
            // C++ fields into the return slot, and leave x a live moved-from object for its owner.
            if (!defaultValue && !namedLocal && !nativeSretReturn && structType != nullptr
                && !cxxReturnTernary && returnNV.Storage == nullptr && returnNV.IsExplicitMove
                && !returnNV.TypeAndValue.Pointer
                && returnNV.TypeAndValue.TypeName == returnTypeName)
                if (auto* loaded = llvm::dyn_cast_or_null<llvm::LoadInst>(returnNV.Primary))
                {
                    auto* source = loaded->getPointerOperand();
                    compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                    compiler->builder->CreateStore(returnNV.Primary, source);
                    const std::string movedName = compiler->FindVariableNameByStorage(source);
                    if (!movedName.empty()) compiler->MarkVariableNotExplicitlyMovedNull(movedName);
                    if (compiler->EmitLoweredMemberwiseMove(returnTypeName, structType,
                                                            cxxSretDest, source,
                                                            "into the return slot"))
                    {
                        bool movedParameter = false;
                        for (const auto& frame : std::ranges::reverse_view(compiler->stackNamedVariable))
                        {
                            for (const auto& [name, variable] : frame.namedVariable)
                                if (variable.Storage == source && !variable.TypeAndValue.Pointer
                                    && variable.TypeAndValue.TypeName == returnTypeName)
                                {
                                    localStorage = source;
                                    namedLocal = true;
                                    break;
                                }
                            if (namedLocal) break;
                            for (const auto& [name, variable] : frame.functionArgument)
                                if (variable.Storage == source && !variable.TypeAndValue.Pointer
                                    && variable.TypeAndValue.TypeName == returnTypeName)
                                {
                                    movedParameter = true;
                                    localStorage = source;
                                    break;
                                }
                            if (movedParameter) break;
                        }
                        finishReturnedLocal(localStorage == nullptr ? source : localStorage);
                        return;
                    }
                }
            loweredValueReturn = true;
        }

        if (cxxSretReturn && !loweredValueReturn)
        {
            auto finishCxxSretReturn = [&]() {
                ProcessPlusPlus();
                compiler->FlushOwnedTemps();
                compiler->CreateReturnCall(nullptr);
            };
            if (cxxReturnTernaryFailed)
            {
                if (compiler->IsImmovableCFlatStruct(compiler->currentFunctionReturnTypeName))
                    LogErrorContext(errCtx, std::format(
                        "cannot return a value of [immovable] type '{}' by value - the value would be moved "
                        "out of its construction site (return a pointer, or construct it in the caller)",
                        SpellDiagnosticType(*compiler, compiler->currentFunctionReturnTV)));
                LogErrorContext(errCtx, std::format(
                    "cannot return C++ class '{}' from this conditional expression",
                    compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler))));
                return;
            }
            if (cxxReturnCallConstructed || cxxReturnTernaryConstructed)
            {
                finishCxxSretReturn();
                return;
            }
            if (defaultValue)
            {
                std::string ctorError;
                compiler->TryBindCxxImplicitDefaultCtor(
                    compiler->currentFunctionReturnTypeName, ctorError);
                const auto* ctor = compiler->FindCxxDefaultCtor(
                    compiler->currentFunctionReturnTypeName);
                if (ctor == nullptr)
                {
                    std::string ambiguityError;
                    if (compiler->CxxDefaultCtorAmbiguityError(
                            compiler->currentFunctionReturnTypeName, ambiguityError))
                        LogErrorContext(errCtx, ambiguityError);
                    LogErrorContext(errCtx, ctorError.empty()
                        ? std::format("C++ class '{}' has no default constructor cflat can call",
                            compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler)))
                        : ctorError);
                    return;
                }
                compiler->EmitCxxStructorCall(compiler->currentFunctionReturnTypeName,
                                               *ctor, cxxSretDest, {});
                finishCxxSretReturn();
                return;
            }

            // NRVO (clang): the candidate local was built in the sret slot at its declaration, so
            // `return s;` has nothing to transfer; only its scope-exit destructor is skipped.
            {
                auto& nrvo = namedReturnElision_;
                if (!defaultValue && nrvo.function == compiler->currentFunction
                    && nrvo.sretStorage != nullptr && nrvo.sretStorage == cxxSretDest
                    && returnNV.Storage == nrvo.sretStorage
                    && returnNV.TypeAndValue.TypeName == compiler->currentFunctionReturnTypeName
                    && !returnNV.TypeAndValue.Pointer)
                {
                    llvm::Value* previousSkip = compiler->returnedStructDtorSkipAlloca;
                    compiler->returnedStructDtorSkipAlloca = nrvo.sretStorage;
                    finishCxxSretReturn();
                    compiler->returnedStructDtorSkipAlloca = previousSkip;
                    return;
                }
            }
            const std::string typeName = compiler->currentFunctionReturnTypeName;
            auto moveExpr = assignExpr != nullptr ? TopLevelMoveExpression(assignExpr) : nullptr;
            const bool explicitMove = moveExpr != nullptr;
            const std::string moveName = explicitMove && moveExpr->unaryExpression() != nullptr
                ? moveExpr->unaryExpression()->getText() : std::string();
            LLVMBackend::NamedVariable source = returnNV;
            bool useMove = false;
            bool xvalueReturn = false;
            bool xvalueConstSource = false;
            std::string sourceName;
            // `move f` of an implicit-this field has a bare name but no local behind it: it takes
            // the parsed field path below, exactly like `move this->f`.
            const bool moveNamesImplicitField = explicitMove && IsBareIdentifierText(moveName)
                && compiler->ScopedLocalOrArgumentStorage(moveName) == nullptr
                && compiler->HasImplicitThisField(moveName);
            // A bare name with no local behind it (a global) takes the parsed path too, like `move global::g`.
            const bool moveNamesLocal = explicitMove && IsBareIdentifierText(moveName)
                && compiler->ScopedLocalOrArgumentStorage(moveName) != nullptr;
            if (moveNamesLocal && !moveNamesImplicitField)
            {
                source = compiler->GetScopedLocalOrArgument(moveName);
                sourceName = moveName;
                useMove = true;
            }
            else if (!explicitMove && IsBareIdentifierText(retText)
                && compiler->IsFunctionParameter(retText)
                && !returnNV.TypeAndValue.Pointer
                && compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName)
                && IsLastUseOfForeignCxxParam(compiler, assignExpr, returnNV,
                                              /*allowMoveOnlyReturn=*/true))
            {
                source = compiler->GetScopedLocalOrArgument(retText);
                sourceName = retText;
                useMove = true;
            }
            // `return p;` of a by-value trivially copyable class parameter is an xvalue too
            // ([class.copy.elision]p3): a deleted copy leaves its move usable.
            else if (!explicitMove && IsBareIdentifierText(retText)
                && compiler->IsFunctionParameter(retText)
                && !returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.IsAlias
                && returnNV.FieldName.empty() && !returnNV.IsElementAccess
                && compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
                && !compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName)
                && compiler->FunctionArgumentStorage(retText) == returnNV.Storage
                && compiler->CxxTrivialCopyCtorRefusal(returnNV.TypeAndValue.TypeName, false, false)
                    != LLVMBackend::CxxCopyCtorFault::None
                && compiler->CxxTrivialCopyCtorRefusal(returnNV.TypeAndValue.TypeName, false, true)
                    == LLVMBackend::CxxCopyCtorFault::None)
            {
                source = compiler->GetScopedLocalOrArgument(retText);
                sourceName = retText;
                useMove = true;
            }
            else if (!explicitMove && IsBareIdentifierText(retText)
                && compiler->FunctionArgumentValue(retText) == nullptr
                && compiler->ScopedLocalOrArgumentStorage(retText) != nullptr
                // A static local outlives the call: `return s;` runs the copy constructor.
                && !compiler->GetScopedLocalOrArgument(retText).IsStaticLocal
                && !compiler->GetScopedLocalOrArgument(retText).IsBorrowed
                && !compiler->GetScopedLocalOrArgument(retText).IsBorrowedOwningValue
                && !compiler->GetScopedLocalOrArgument(retText).IsAliasBorrow
                && !compiler->GetScopedLocalOrArgument(retText).IsRangeForBorrow
                && !compiler->GetScopedLocalOrArgument(retText).IsClosureRefCapture
                && !compiler->GetScopedLocalOrArgument(retText).IsClosureValueCapture)
            {
                source = compiler->GetScopedLocalOrArgument(retText);
                sourceName = retText;
                useMove = true;
            }
            else if (!explicitMove && compiler->IsCxxRvalueRefClassResult(returnNV)
                && returnNV.TypeAndValue.TypeName == typeName)
            {
                // A `T&&` / `const T&&` result (std.move(x)) is an xvalue: clang selects the
                // constructor into the return slot.
                xvalueConstSource = returnNV.TypeAndValue.CxxConstRef();
                xvalueReturn = true;
                source.Storage = returnNV.Primary;
                source.TypeAndValue.Pointer = false;
                source.TypeAndValue.IsRvalueRef = false;
            }
            else if (compiler->lastCxxRetTemp_ != nullptr
                && returnNV.TypeAndValue.TypeName == typeName
                && ((returnNV.Primary != nullptr
                        && returnNV.Primary == compiler->lastCxxRetValue_)
                    || returnNV.Storage == compiler->lastCxxRetTemp_))
            {
                // Only the OUTERMOST call's temporary is moved, as in a C++ local declaration.
                source.Storage = compiler->lastCxxRetTemp_;
                useMove = true;
            }
            else if (returnNV.IsRvalue && returnNV.Storage != nullptr)
            {
                useMove = true;
            }

            if (!explicitMove && IsBareIdentifierText(retText) && source.Storage != nullptr
                && !source.TypeAndValue.Pointer && source.TypeAndValue.TypeName != typeName
                && source.TypeAndValue.IsFloatingPoint() == -1
                && compiler->CanImplicitlyConstructCxxClass(
                    source, compiler->currentFunctionReturnTV, true))
            {
                std::string wrapperName;
                std::string wrapperError;
                // A returned local or parameter is an xvalue (C++20 implicit move): clang's copy-init
                // overload resolution runs on the rvalue first; the lvalue wrapper is its fallback.
                const bool movableReturn = IsImplicitMoveReturnLocal(compiler, assignExpr, source,
                                                                     typeName, explicitMove);
                auto sourceArg = source;
                bool requested = false;
                if (movableReturn)
                {
                    // A named source is an lvalue to the wrapper unless it is an explicit move.
                    sourceArg.IsRvalue = true;
                    sourceArg.IsExplicitMove = true;
                    requested = compiler->RequestCxxVariadicConstructor(
                        typeName, { sourceArg }, wrapperName, wrapperError, /*copyInit*/ true);
                }
                if (!requested)
                {
                    sourceArg = source;
                    requested = compiler->RequestCxxVariadicConstructor(
                        typeName, { sourceArg }, wrapperName, wrapperError, /*copyInit*/ true);
                }
                if (requested)
                {
                    LLVMBackend::NamedVariable self;
                    self.Primary = cxxSretDest;
                    self.BaseType = cxxSretDest->getType();
                    self.TypeAndValue.TypeName = typeName;
                    self.TypeAndValue.Pointer = true;
                    self.IsRvalue = true;
                    sourceArg.TypeAndValue.VariableName.clear();
                    compiler->CreateOverloadedFunctionCall(wrapperName, { self, sourceArg });
                    finishCxxSretReturn();
                    return;
                }
            }

            // R5: `return new T();` / `return move p;` from a `unique T*` (std::unique_ptr<T>)
            // function adopts the raw pointer; the value is the one evaluated before any nulling.
            {
                LLVMBackend::NamedVariable adoptSource = returnNV;
                if (adoptSource.CallerName.empty()) adoptSource.CallerName = sourceName;
                if (explicitMove) adoptSource.IsExplicitMove = true;
                if (compiler->IsRawPointerForCxxUniquePtr(typeName, adoptSource))
                {
                    compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                    if (compiler->TryAdoptRawPointerIntoCxxUniquePtr(typeName, cxxSretDest,
                                                                     adoptSource, "the return value",
                                                                     &compiler->currentFunctionReturnTV))
                    {
                        finishCxxSretReturn();
                        return;
                    }
                }
                // A C++ reference result of the pointee is a borrow, never an owner to adopt.
                const std::string uqPointee = compiler->CxxUniquePtrPointee(typeName);
                if (!uqPointee.empty() && adoptSource.TypeAndValue.IsAlias
                    && !adoptSource.TypeAndValue.Pointer
                    && compiler->ResolveTypeAlias(adoptSource.TypeAndValue.TypeName) == uqPointee)
                {
                    const std::string borrowed = compiler->BorrowedSourceDiagnosticName(adoptSource);
                    LogErrorContext(errCtx, std::format(
                        "cannot return borrowed value '{}' as '{}'; the return type owns the pointee - "
                        "use 'new', a move source, or a move-returning call",
                        borrowed.empty() ? std::string("expression") : borrowed,
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = typeName })));
                    return;
                }
            }
            // Plan converting-constructors.md point 1: `return u;` is `return T(u);`, built
            // straight into the return slot.
            if (source.Storage == nullptr || source.TypeAndValue.Pointer
                || source.TypeAndValue.TypeName != typeName)
            {
                std::string refusal;
                LLVMBackend::NamedVariable converted = returnNV;
                compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                const auto verdict = ConvertThroughCxxReturnCtor(
                    compiler, converted, returnNV, assignExpr, typeName, cxxSretDest, refusal,
                    explicitMove);
                if (verdict == LLVMBackend::CxxConvertingCtorResult::Converted)
                {
                    finishCxxSretReturn();
                    return;
                }
                if (verdict == LLVMBackend::CxxConvertingCtorResult::Refused)
                {
                    LogErrorContext(errCtx, std::format(
                        "cannot return C++ class '{}' from this expression; {}",
                        compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler)),
                        refusal));
                    return;
                }
            }
            if (source.Storage == nullptr || source.TypeAndValue.TypeName != typeName
                || source.TypeAndValue.Pointer)
            {
                if (returnNV.TypeAndValue.IsRvalueRef)
                {
                    LLVMBackend::TypeAndValue referent = returnNV.TypeAndValue;
                    referent.IsRvalueRef = false;
                    if (referent.ElemPointer) referent.ElemPointer = false;
                    else referent.Pointer = false;
                    LogErrorContext(errCtx, std::format(
                        "cannot return C++ class '{}' from the rvalue reference '{}&&' this call "
                        "returns; only a '{}&&' result move-constructs it",
                        compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler)),
                        SpellDiagnosticType(*compiler, referent),
                        compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler))));
                    return;
                }
                LogErrorContext(errCtx, std::format(
                    "cannot return C++ class '{}': the expression has no constructible source",
                    compiler->DisplayCxxClassName(CurrentReturnTypeSpelling(compiler))));
                return;
            }
            // A register-returned call temp (trivial_abi) is the return value: adopt it, no move.
            if (MainListener::AdoptRegisterOwnedCallTemp(compiler, source, cxxSretDest, typeName))
            {
                finishCxxSretReturn();
                return;
            }
            compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
            if (xvalueReturn)
            {
                std::string refusal;
                if (!compiler->EmitCxxXvalueTransfer(typeName, cxxSretDest, source.Storage,
                                                     xvalueConstSource, false, refusal))
                    LogErrorContext(errCtx, refusal);
                finishCxxSretReturn();
                return;
            }
            const bool constMoveSource = explicitMove && !sourceName.empty()
                && compiler->CxxConstReceiverKind(source) != 0;
            if (explicitMove && !sourceName.empty()
                && compiler->CxxExplicitMoveNeedsTransfer(typeName, constMoveSource, false))
            {
                std::string refusal;
                if (!compiler->EmitCxxExplicitMoveTransfer(typeName, cxxSretDest, source.Storage,
                        constMoveSource, false, sourceName, refusal))
                    LogErrorContext(errCtx, refusal);
            }
            else
            {
                // `return (T)a;` is a same-class cast: direct-initialization, explicit copy allowed.
                auto* castReturn = assignExpr != nullptr ? tryGetCastExpression(assignExpr) : nullptr;
                bool directInit = false;
                if (castReturn != nullptr && castReturn->castTypeName() != nullptr
                    && !CastIsCallSpelling(castReturn))
                {
                    const auto castType = ParseCastTypeName(castReturn->castTypeName(), false,
                                                            castReturn);
                    directInit = !castType.Pointer && !castType.ElemPointer && !castType.IsArrayView
                        && compiler->ResolveTypeAlias(castType.TypeName)
                            == compiler->ResolveTypeAlias(typeName);
                }
                // A forwarding constructor template can beat the copy constructors for the
                // rvalue source (clang's implicit-move pick): ask clang for that class.
                const auto* returnClass = useMove ? compiler->GetCxxClassInfo(typeName) : nullptr;
                compiler->EmitCxxCopyOrMoveConstruct(typeName, cxxSretDest, source.Storage,
                                                     useMove, "into the return slot", {}, false,
                                                     directInit,
                                                     returnClass != nullptr
                                                         && returnClass->hasCtorTemplate,
                                                     /*rvaluePickFallback*/ true);
            }
            if (useMove && !sourceName.empty()) compiler->MarkVariableMoved(sourceName);
            finishCxxSretReturn();
            return;
        }

        if (compiler->HasRawNewArrayProvenance(returnNV)
            && returnNV.TypeAndValue.Pointer
            && !compiler->currentFunctionReturnTV.Pointer
            && compiler->IsCoreUniqueType(compiler->currentFunctionReturnTV.TypeName))
        {
            std::string sourceName;
            if (assignExpr != nullptr)
                if (auto* move = TopLevelMoveExpression(assignExpr);
                    move != nullptr && move->unaryExpression() != nullptr)
                    sourceName = move->unaryExpression()->getText();
            if (sourceName.empty())
                sourceName = returnNV.CallerName.empty()
                    ? returnNV.TypeAndValue.VariableName : returnNV.CallerName.get();
            if (sourceName.empty()) sourceName = retText;
            std::string pointee = MangledGenericArgument(
                *compiler, compiler->currentFunctionReturnTV.TypeName);
            std::string shownPointee = SpellType(*compiler,
                LLVMBackend::TypeAndValue{ .TypeName = pointee });
            LogErrorContext(errCtx, std::format(
                "cannot return owning heap array '{}' as '{}': unique<T> does not own arrays - "
                "return 'move {}*' instead",
                sourceName,
                SpellType(*compiler, compiler->currentFunctionReturnTV),
                shownPointee));
        }

        // A raw heap array handed back through a bare `T*` / `T[]` return loses its element count
        // at the boundary (only `move T*` carries one), so the caller can never free it correctly.
        // `alias T*` is the documented hand-managed spelling and stays legal.
        // `return v;` of a fixed array from a `T*` or 'auto' function hands out its first element's address.
        const bool returnsDecayedArray = !returnNV.TypeAndValue.IsArrayView
            && (returnNV.TypeAndValue.ConstArraySize > 0 || returnNV.TypeAndValue.IsFixedArrayRow())
            && (autoReturnSite || compiler->currentFunctionReturnTV.Pointer);
        // The frame root a `T[]` return reaches (NESC's walk): a fixed array, a row, an array or view
        // field read, or a `?:` join of fixed arrays (registered as a raw array result, not from `new`).
        auto returnFrameViewRoot = [&]() -> FrameViewRoot {
            if (!(compiler->currentFunctionReturnIsArrayView || returnsDecayedArray
                    || (autoReturnSite && returnNV.TypeAndValue.IsArrayView))
                || compiler->builder->GetInsertBlock() == nullptr)
                return {};
            llvm::Value* value = returnNV.Primary;
            llvm::Value* unloadedSlot = nullptr;
            if (value == nullptr && returnNV.Storage != nullptr)
            {
                // A view local or field is read later; a fixed array (or a row of one) decays to its storage.
                // Only array storage decays; a struct owner (`array<int> a`) is the type gate's to refuse.
                auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(returnNV.Storage);
                auto* gep = llvm::dyn_cast<llvm::GEPOperator>(returnNV.Storage);
                if ((returnNV.TypeAndValue.Pointer && !returnsDecayedArray) || returnNV.TypeAndValue.IsArrayView)
                    unloadedSlot = returnNV.Storage;
                else if ((alloca != nullptr && alloca->getAllocatedType()->isArrayTy())
                    || (gep != nullptr && gep->getResultElementType()->isArrayTy()))
                    value = returnNV.Storage;
                // `hits[0].name`: an 'alias T*' getter hands out the pointer its element holds, not frame storage.
                if (returnsDecayedArray && value != nullptr)
                {
                    llvm::Value* base = value->stripPointerCasts();
                    while (auto* step = llvm::dyn_cast<llvm::GEPOperator>(base))
                        base = step->getPointerOperand()->stripPointerCasts();
                    const auto* getter = llvm::dyn_cast<llvm::CallBase>(base);
                    const auto* symbol = getter != nullptr && getter->getCalledFunction() != nullptr
                        ? compiler->FindSymbolForFunction(getter->getCalledFunction()) : nullptr;
                    if (symbol != nullptr && symbol->ReturnType.IsAlias && symbol->ReturnType.Pointer) return {};
                }
            }
            return FrameRootOfView(value, unloadedSlot);
        };
        const auto* rawReturn = compiler->FindRawArrayResult(returnNV.Primary);
        if (returnNV.TypeAndValue.Pointer
            && compiler->currentFunctionReturnTV.Pointer
            && !compiler->currentFunctionReturnTV.IsAlias
            && !compiler->currentFunctionReturnTV.IsMove
            && !compiler->IsCoreUniqueReleaseResult(returnNV.Primary)
            && !returnNV.IsCoreUniqueRelease
            && !(rawReturn != nullptr && rawReturn->FixedArrayJoin)
            && (compiler->HasRawNewArrayProvenance(returnNV)
                || (rawReturn != nullptr && !rawReturn->IsArrayView))
            && returnFrameViewRoot().Root == nullptr)
        {
            std::string sourceName = returnNV.CallerName.empty()
                ? returnNV.TypeAndValue.VariableName : returnNV.CallerName.get();
            if (sourceName.empty()) sourceName = "from 'new'";
            else sourceName = "'" + sourceName + "'";
            // The suggestions name the ELEMENT type: spelling the return type here would carry
            // its '[]' / '*' declarator into 'array<Y[]>' and 'move Y[][]'.
            std::string elemShown = CurrentReturnBaseTypeSpelling(compiler);
            LogErrorContext(errCtx, compiler->LocalizeMessage(
                "cannot return the heap array {} as '{}': the element count is lost at the return - "
                "return 'array<{}>' or 'move {}[]' (which carries the count) instead",
                { sourceName, CurrentReturnTypeSpelling(compiler), elemShown, elemShown }));
        }

        if (returnNV.ContainsBondedClosure)
            LogErrorContext(errCtx,
                "cannot return a holder containing a bonded closure - the closure would outlive its captured local");

        // GetFunctionType hands an `extern` (C ABI) function the by-value return shape, so the
        // reference ABI holds only where the emitted function really returns a pointer. Comparing
        // against the ABI type keeps this site and GetFunctionType from drifting apart.
        auto* currentFn = compiler->builder->GetInsertBlock() != nullptr
            ? compiler->builder->GetInsertBlock()->getParent() : nullptr;
        const bool aliasRefReturn = compiler->currentFunctionReturnTV.IsAlias
            && !compiler->currentFunctionReturnTV.Pointer
            && currentFn != nullptr
            && currentFn->getReturnType()
                == compiler->GetFunctionReturnABIType(compiler->currentFunctionReturnTV);

        // A non-pointer alias return is a reference to the source slot. It must have storage,
        // and that storage must outlive this frame; returning a by-value snapshot would silently
        // restore the old broken ABI and returning an alloca would dangle immediately.
        if (aliasRefReturn)
        {
            if (returnNV.Storage == nullptr && returnNV.TypeAndValue.IsAlias
                && returnNV.Primary != nullptr && returnNV.Primary->getType()->isPointerTy()
                && compiler->GetEncodedClosureType(returnNV.TypeAndValue.TypeName) != nullptr)
            {
                // A closure alias call returns the address of its caller-owned closure slot.
                returnNV.Storage = returnNV.Primary;
            }
            if (returnNV.Storage == nullptr)
                LogErrorContext(errCtx,
                    "cannot return an 'alias' value without addressable storage; return a live "
                    "lvalue rather than a temporary value");
            std::unordered_set<llvm::Value*> visitedAliasRoots;
            std::function<bool(llvm::Value*, unsigned)> aliasSourcePointsIntoFrame;
            aliasSourcePointsIntoFrame = [&](llvm::Value* value, unsigned depth) -> bool {
                if (value == nullptr || depth > 32) return false;
                value = value->stripPointerCasts();
                if (!visitedAliasRoots.insert(value).second) return false;
                // A by-value param the callee owns (a non-copyable sink, e.g. one a lambda writes) is
                // the callee's value, not the caller's slot: no alias of it can outlive the frame.
                if (llvm::isa<llvm::Argument>(value))
                {
                    const auto* binding = compiler->FindVariableByStorage(value);
                    return binding != nullptr && binding->IsOwningStruct;
                }

                llvm::Value* storageRoot = value;
                while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(storageRoot))
                    storageRoot = gep->getPointerOperand()->stripPointerCasts();
                const bool isJoinRoot = llvm::isa<llvm::PHINode>(storageRoot)
                    || llvm::isa<llvm::SelectInst>(storageRoot);
                // Any frame slot is the callee's own, even a by-value param spilled to one
                // (`a = b; return c ? a : b;`): it dies with the frame. Only an argument is caller-owned.
                if (!isJoinRoot && PointsIntoStackFrame(value)) return true;

                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                {
                    for (llvm::Value* incoming : phi->incoming_values())
                        if (aliasSourcePointsIntoFrame(incoming, depth + 1)) return true;
                    return false;
                }
                if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                    return aliasSourcePointsIntoFrame(select->getTrueValue(), depth + 1)
                        || aliasSourcePointsIntoFrame(select->getFalseValue(), depth + 1);
                if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                    return aliasSourcePointsIntoFrame(gep->getPointerOperand(), depth + 1);

                auto* call = llvm::dyn_cast<llvm::CallBase>(value);
                // A new-expression result (`(new R())->v`) has no owner that outlives the frame.
                if (compiler->IsOwnedNewTemp(value)) return true;
                if (IsFrameOwnedBorrowingMemberCall(compiler, value)) return true;
                if (call != nullptr && call->getType()->isPointerTy())
                {
                    bool statementOwnedTempRoot = false;
                    CallResultFrameBorrowKind(call, compiler, currentFn, nullptr,
                                              &statementOwnedTempRoot);
                    if (statementOwnedTempRoot) return true;
                }
                if (call == nullptr || call->getCalledFunction() == nullptr) return false;
                const auto* symbol = compiler->FindSymbolForFunction(call->getCalledFunction());
                if (symbol == nullptr || symbol->IsCxx || symbol->ReturnType.Pointer
                    || (!symbol->ReturnType.IsAlias && !symbol->ReturnsAlias))
                    return false;

                // Method symbols may list the receiver as their first parameter.
                const unsigned paramOffset = symbol->IsMethod
                    && symbol->Parameters.size() < call->arg_size() ? 1 : 0;
                for (unsigned i = 0; i < call->arg_size(); ++i)
                {
                    bool mayReturnArgument = symbol->IsMethod && i == 0;
                    if (i >= paramOffset)
                    {
                        const size_t paramIndex = i - paramOffset;
                        if (paramIndex < symbol->Parameters.size())
                        {
                            const auto& param = symbol->Parameters[paramIndex];
                            mayReturnArgument = mayReturnArgument || param.IsAlias
                                || (symbol->ReturnsAliasOfByValueParam && !param.Pointer
                                    && !param.IsMove
                                    && compiler->ResolveTypeAlias(param.TypeName)
                                        == compiler->ResolveTypeAlias(symbol->ReturnType.TypeName));
                        }
                    }
                    if (mayReturnArgument
                        && aliasSourcePointsIntoFrame(call->getArgOperand(i), depth + 1))
                        return true;
                }
                return false;
            };
            if (aliasSourcePointsIntoFrame(returnNV.Storage, 0))
            {
                // An alias LOCAL bound to a frame-local owner is still frame storage, so the
                // borrow marker cannot excuse it - only a caller-owned by-value param can, and that
                // one is the argument itself (a spilled copy of it is frame storage).
                if (!(llvm::isa<llvm::Argument>(returnNV.Storage)
                        && IsBorrowedByValueParamBinding(compiler, returnNV)))
                {
                    if (NamedVarIsString(returnNV))
                        LogErrorContext(errCtx,
                            "cannot return an 'alias' string value that borrows frame-local storage; "
                            "the buffer would dangle when the function returns");
                    else
                        LogErrorContext(errCtx,
                            "cannot return an 'alias' value that borrows frame-local storage; "
                            "the referenced object would dangle when the function returns");
                }
            }
        }

        // Implicit move from a whole local owning value return. Resolve the source by the
        // return operand's storage so `(local = rhs)` follows the same path as `local`.
        // Borrowing locals and borrowed by-value parameters stay excluded.
        const bool returnsNamedLvalue = assignExpr != nullptr
            && TopLevelMoveExpression(assignExpr) == nullptr
            && (IsNamedIdentityCastOperand(compiler, assignExpr, returnNV)
                || SoleAssignmentExpression(assignExpr) != nullptr);
        if (returnsNamedLvalue)
        {
            LLVMBackend::NamedVariable localNV;
            std::string retName;
            if (returnNV.Storage != nullptr)
                for (const auto& frame : std::ranges::reverse_view(compiler->stackNamedVariable))
                {
                    auto findStorage = [&](const auto& bindings) {
                        for (const auto& [name, binding] : bindings)
                            if (binding.Storage == returnNV.Storage)
                            {
                                localNV = binding;
                                retName = name;
                                return true;
                            }
                        return false;
                    };
                    if (findStorage(frame.functionArgument) || findStorage(frame.namedVariable))
                        break;
                }
            bool movableLocalReturn =
                !retName.empty()
                && !localNV.TypeAndValue.TypeName.empty()
                && !localNV.TypeAndValue.Pointer && !localNV.TypeAndValue.ElemPointer
                && localNV.Storage != nullptr
                && compiler->IsDataStructure(localNV.TypeAndValue.TypeName)
                && compiler->IsOwningValueType(localNV.TypeAndValue.TypeName)
                && compiler->ReturnTakesOwnerOf(localNV.TypeAndValue.TypeName)
                && !compiler->currentFunctionReturnTV.Pointer
                && !localNV.IsAliasBorrow && !localNV.BorrowsOwnedString
                // A static local outlives the call: its value is copied, never handed over.
                && !localNV.IsStaticLocal
                // A range-for variable's Storage is the container's element slot, not a local.
                && !localNV.IsRangeForBorrow
                && localNV.RareFields.get().BorrowedUniqueField.empty()
                && !compiler->IsBorrowStringParamStorage(localNV.Storage)
                && !IsBorrowedStructParameter(compiler, retName);
            if (movableLocalReturn)
            {
                llvm::Value* snapshot = LoadNamedVariable(localNV);
                if (llvm::Type* st = compiler->GetType(localNV.TypeAndValue))
                    compiler->builder->CreateStore(
                        llvm::ConstantAggregateZero::get(st), localNV.Storage);
                compiler->lastOwningResult = true;
                returnNV.Primary = snapshot;
                returnNV.Storage = nullptr;
                returnNV.CallerName.clear();
                returnNV.IdentifierLine = 0;
            }
        }

        // Returning a raw `T*` as a `T[]` return type would forge the noalias
        // contract (a view must span a whole allocation). Decay T[]->T* is fine.
        if (compiler->currentFunctionReturnIsArrayView
            && returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.IsArrayView)
            LogErrorContext(errCtx, "cannot return a raw pointer 'T*' as an array-view 'T[]' - "
                "a view must span a whole allocation (from 'new T[n]' or another 'T[]'); "
                "the 'T[] -> T*' decay is one-way");
        // Primitive axis of the same gate: `return runtimeInt;` from a 'T[]' function hands the
        // caller a number to index as an address; only a folded zero is the null view.
        RejectPrimitiveValueIntoArrayView(errCtx, compiler->currentFunctionReturnTV, returnNV);
        // Element axis of the same gate: the returned view must index by the declared element.
        {
            std::string retDestElement;
            std::string retSrcElement;
            if (compiler->ArrayViewElementMismatch(compiler->currentFunctionReturnTV,
                                                  returnNV.TypeAndValue,
                                                  retDestElement, retSrcElement))
                LogErrorContext(errCtx, compiler->LocalizeMessage(
                    "cannot return an array view of '{}' from a function whose return element is "
                    "'{}' - the view's element type and pointer depth must match the return type",
                    { retSrcElement, retDestElement }));
        }
        // Return leg of the code-value store gate: `return w;` from a `Rec*`
        // function handed the caller a code address to write through.
        if (compiler->CodeValueIntoDataDestination(
                returnNV, compiler->currentFunctionReturnTV))
        {
            const auto& retTV = compiler->currentFunctionReturnTV;
            LogErrorContext(errCtx, compiler->DescribeCodeValueIntoData(
                CodeValueDestSpelling(retTV), "return", CodeValueCastAdvice(retTV)));
        }
        const bool coreUniqueMoveParamInterfaceReturn = compiler->currentFunctionReturnTV.IsMove
            && compiler->currentFunctionReturnTV.IsFatInterfaceValue()
            && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName)
            && compiler->IsMoveOrCoreUniqueValue(returnNV.TypeAndValue)
            && compiler->IsFunctionParameterStorage(returnNV.Storage)
            && !returnNV.IsExplicitMove;
        if (coreUniqueMoveParamInterfaceReturn)
        {
            CheckMovedValueRead(returnNV, nullptr);
            returnNV.IsExplicitMove = true;
        }
        // The held interface value replaces an aliased owner below: the borrow is remembered for its check.
        bool aliasedInterfaceOwnerReturn = false;
        // A desugared unique<T> local or parameter returned through an owning interface return releases
        // its raw pointee for the existing interface boxing path. The wrapper slot is nulled first,
        // so its normal scope-exit destructor remains harmless.
        // Only an owning return type takes the object; a plain one lends it.
        bool ownerLentByReturn = returnNV.Storage != nullptr
            && LendReturnedOwnerAsInterface(errCtx, returnNV, returnNV.Primary, aliasRefReturn);
        if (ownerLentByReturn) {
        }
        else if (compiler->currentFunctionReturnTV.IsInterface
            && !returnNV.TypeAndValue.Pointer
            && !RejectOwnerArrayInterfaceUpcast(
                assignExpr, returnNV, compiler->currentFunctionReturnTV.TypeName)
            && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName)
            && returnNV.Storage != nullptr)
        {
            const auto& uniqueData = compiler->GetDataStructure(returnNV.TypeAndValue.TypeName);
            for (size_t i = 0; i < uniqueData.StructFields.size(); i++)
                if (uniqueData.StructFields[i].VariableName == "_p")
                {
                    auto* pointerField = compiler->CreateStructGEP(
                        returnNV.BaseType, returnNV.Storage, (uint32_t)i);
                    auto* raw = compiler->CreateLoad(pointerField);
                    compiler->builder->CreateStore(
                        llvm::Constant::getNullValue(raw->getType()),
                        pointerField);
                    compiler->RecordNullSet(returnNV.CallerName);
                    compiler->lastOwningResult = true;
                    aliasedInterfaceOwnerReturn = uniqueData.StructFields[i].IsInterface
                        && SourceIsDanglingAliasBorrow(compiler, returnNV);
                    returnNV.Primary = raw;
                    returnNV.TypeAndValue.TypeName = MangledGenericArgument(
                        *compiler, returnNV.TypeAndValue.TypeName);
                    returnNV.TypeAndValue.IsInterface = uniqueData.StructFields[i].IsInterface;
                    returnNV.TypeAndValue.Pointer = !returnNV.TypeAndValue.IsInterface;
                    returnNV.TypeAndValue.IsMove = true;
                    returnNV.IsOwning = true;
                    break;
                }
        }
        /*
         * `C* f() { return cppRefCall(); }` binds to the referent like declaration and `=` forms.
         * The pointer is borrowed: a non-alias return rejects any receiver or pointer argument
         * rooted in this frame; alias returns keep the manual lifetime override.
         */
        llvm::Value* cxxRefReturnAddr = nullptr;
        bool cxxReferenceResultTernaryJoin = false;
        if (!aliasRefReturn && assignExpr != nullptr)
        {
            const auto& retTV = compiler->currentFunctionReturnTV;
            llvm::Value* cxxReturnSource = returnNV.Storage != nullptr
                ? returnNV.Storage : returnNV.Primary;
            auto* returnFunction = compiler->builder->GetInsertBlock() != nullptr
                ? compiler->builder->GetInsertBlock()->getParent() : nullptr;
            const auto* returnSymbol = returnFunction != nullptr
                ? compiler->FindSymbolForFunction(returnFunction) : nullptr;
            const bool declaredAliasReturn = retTV.IsAlias
                || (returnSymbol != nullptr && returnSymbol->ReturnsAlias)
                || (returnFunction != nullptr && returnFunction->getName().contains(".a$"));
            LLVMBackend::TypeAndValue refDest = retTV;
            const bool uniqueDest = !retTV.Pointer && compiler->IsCoreUniqueType(retTV.TypeName);
            if (uniqueDest)
            {
                refDest = LLVMBackend::TypeAndValue{};
                refDest.TypeName = MangledGenericArgument(*compiler, retTV.TypeName);
                refDest.Pointer = true;
            }
            cxxRefReturnAddr = compiler->CxxReferenceResultAsPointer(
                refDest, returnNV, "the return value");
            if (!declaredAliasReturn && (retTV.Pointer || uniqueDest))
            {
                std::unordered_set<llvm::Value*> visited;
                bool frameRootedReferenceFound = false;
                bool sawReferenceResultCall = false;
                bool onlyReferenceResultArms = true;
                const bool sourceIsNullCoalesceJoin =
                    compiler->FindNullCoalesceJoin(cxxReturnSource) != nullptr;
                const bool sourceIsJoin = llvm::isa_and_nonnull<llvm::PHINode>(cxxReturnSource)
                    || llvm::isa_and_nonnull<llvm::SelectInst>(cxxReturnSource)
                    || sourceIsNullCoalesceJoin;
                // An argument is frame-rooted directly, or through a nested C++ reference-result
                // call whose own receiver/arguments are (`local_ref(local_ref(lc))`).
                const std::function<bool(llvm::Value*, unsigned)> argumentRootedInFrame =
                    [this](llvm::Value* arg, unsigned depth) {
                        return CxxArgumentRootedInFrame(arg, depth);
                    };
                auto argumentComesFromGlobal = [](llvm::Value* arg) {
                    std::unordered_set<llvm::Value*> seen;
                    std::function<bool(llvm::Value*)> fromGlobal = [&](llvm::Value* value) {
                        if (value == nullptr || !value->getType()->isPointerTy()) return false;
                        value = value->stripPointerCasts();
                        if (!seen.insert(value).second) return false;
                        if (llvm::isa<llvm::GlobalValue>(value)) return true;
                        if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                            return fromGlobal(gep->getPointerOperand());
                        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                            return fromGlobal(load->getPointerOperand());
                        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                            return fromGlobal(select->getTrueValue())
                                || fromGlobal(select->getFalseValue());
                        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                            for (llvm::Value* incoming : phi->incoming_values())
                                if (fromGlobal(incoming)) return true;
                        return false;
                    };
                    return fromGlobal(arg);
                };
                std::function<void(llvm::Value*)> rejectFrameRootedReferenceArm;
                rejectFrameRootedReferenceArm = [&](llvm::Value* value) {
                    if (value == nullptr || frameRootedReferenceFound) return;
                    value = value->stripPointerCasts();
                    if (!visited.insert(value).second) return;
                    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                    {
                        for (llvm::Value* incoming : phi->incoming_values())
                            rejectFrameRootedReferenceArm(incoming);
                        return;
                    }
                    if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                    {
                        rejectFrameRootedReferenceArm(select->getTrueValue());
                        rejectFrameRootedReferenceArm(select->getFalseValue());
                        return;
                    }
                    if (const auto* join = compiler->FindNullCoalesceJoin(value))
                    {
                        for (const auto& arm : join->Arms)
                            rejectFrameRootedReferenceArm(arm.Value);
                        return;
                    }
                    if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                    {
                        rejectFrameRootedReferenceArm(gep->getPointerOperand());
                        return;
                    }
                    auto* call = llvm::dyn_cast<llvm::CallBase>(value);
                    if (call == nullptr || !compiler->IsAliasValue(call))
                    {
                        onlyReferenceResultArms = false;
                        return;
                    }
                    auto* callee = call->getCalledFunction();
                    const auto* sym = callee != nullptr ? compiler->FindSymbolForFunction(callee)
                                                        : nullptr;
                    if (sym == nullptr || !sym->IsCxx || !sym->ReturnType.IsAlias
                        || sym->ReturnType.Pointer
                        || !compiler->IsCxxRecord(sym->ReturnType.TypeName))
                    {
                        onlyReferenceResultArms = false;
                        return;
                    }
                    sawReferenceResultCall = true;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                    {
                        llvm::Value* arg = call->getArgOperand(i);
                        const bool isReceiver = sym->IsMethod && i == 0;
                        const size_t parameterIndex = i;
                        const bool indirectPointerParameter = !sourceIsNullCoalesceJoin && !isReceiver
                            && parameterIndex < sym->Parameters.size()
                            && (sym->Parameters[parameterIndex].IsCxxRefToPointer
                                || sym->Parameters[parameterIndex].ValuePointerDepth() >= 2);
                        const bool pointerToPointerParameter = !isReceiver
                            && parameterIndex < sym->Parameters.size()
                            && !sym->Parameters[parameterIndex].IsCxxRefToPointer
                            && sym->Parameters[parameterIndex].ValuePointerDepth() >= 2;
                        // A C** holder's stored C* can be rewritten anywhere: never proven, fail closed.
                        const bool frameRootedArgument = argumentRootedInFrame(arg, 0)
                            || pointerToPointerParameter;
                        const bool globalIndirectPointerException = indirectPointerParameter
                            && !pointerToPointerParameter && argumentComesFromGlobal(arg);
                        if (!frameRootedArgument && !globalIndirectPointerException)
                            continue;
                        const std::string role = isReceiver ? "receiver"
                            : std::format("argument #{}", i - (sym->IsMethod ? 1 : 0));
                        LogErrorContext(errCtx, std::format(
                            "cannot return the C++ reference result of '{}' as '{}': its {} in "
                            "'{}' "
                            "refers into a local object that is destroyed when the function "
                            "returns, so the pointer would dangle; declare the return type "
                            "'alias {}' to manage the lifetime by hand",
                            retText, SpellType(*compiler, retTV), role, retText,
                            SpellType(*compiler, retTV)));
                        frameRootedReferenceFound = true;
                        return;
                    }
                };
                rejectFrameRootedReferenceArm(cxxReturnSource);
                cxxReferenceResultTernaryJoin = sourceIsJoin
                    && sawReferenceResultCall && onlyReferenceResultArms;
            }
            if (cxxRefReturnAddr != nullptr)
            {
                returnNV.Primary = cxxRefReturnAddr;
                returnNV.BaseType = cxxRefReturnAddr->getType();
                returnNV.Storage = nullptr;
                returnNV.TypeAndValue.TypeName = refDest.TypeName;
                returnNV.TypeAndValue.Pointer = true;
                returnNV.TypeAndValue.IsAlias = uniqueDest;
                returnNV.IsAliasBorrow = false;
                returnNV.IsAliasReturnBorrow = false;
                returnNV.IsOwning = false;
            }
        }
        /*
         * Address-of a frame local must not escape through a raw pointer return. PHI/select joins
         * expose arms in IR; slot-backed `??` joins expose them through the null-coalesce ledger.
         */
        bool frameLocalPointerReturn = false;
        std::string frameLocalArmJoin;
        bool cflatAliasJoinArm = false;
        bool frameLocalThroughSlot = false;
        std::vector<ReachingSlotSnapshot> rawRechecks;
        // AUTOPTR: an 'auto' function's pointer result is checked like a declared pointer return.
        const bool autoPointerResult = autoReturnSite && (returnNV.TypeAndValue.Pointer
            || (returnNV.Primary != nullptr && returnNV.Primary->getType()->isPointerTy()));
        if (!aliasRefReturn && assignExpr != nullptr && cxxRefReturnAddr == nullptr
            && !cxxReferenceResultTernaryJoin
            && (compiler->currentFunctionReturnTV.Pointer || autoPointerResult))
        {
            std::unordered_set<llvm::Value*> visitedArms;
            auto isCflatAliasCall = [&](llvm::Value* value) -> bool {
                auto* call = llvm::dyn_cast<llvm::CallBase>(value);
                if (call == nullptr || !compiler->IsAliasValue(call)) return false;
                auto* callee = call->getCalledFunction();
                const auto* sym = callee != nullptr ? compiler->FindSymbolForFunction(callee)
                                                    : nullptr;
                return sym != nullptr && !sym->IsCxx && !sym->ReturnType.Pointer
                    && (sym->ReturnType.IsAlias || sym->ReturnsAlias);
            };
            bool insidePointerSlot = false;
            std::function<void(llvm::Value*, const char*, bool)> walkJoinArms;
            walkJoinArms = [&](llvm::Value* value, const char* armJoin, bool selectedArm) {
                if (value == nullptr || frameLocalPointerReturn || cflatAliasJoinArm) return;
                value = value->stripPointerCasts();
                if (!visitedArms.insert(value).second) return;
                if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                {
                    for (llvm::Value* incoming : phi->incoming_values())
                        walkJoinArms(incoming, "?:", true);
                    return;
                }
                if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                {
                    walkJoinArms(select->getTrueValue(), "?:", true);
                    walkJoinArms(select->getFalseValue(), "?:", true);
                    return;
                }
                if (const auto* join = compiler->FindNullCoalesceJoin(value))
                {
                    // A join moved into an owning raw declaration hands its arms to the caller.
                    if (join->MovedOutToOwner) return;
                    for (const auto& arm : join->Arms)
                        walkJoinArms(arm.Value, "??", true);
                    return;
                }
                if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                {
                    walkJoinArms(gep->getPointerOperand(), armJoin, false);
                    return;
                }
                // A pointer local or a reassigned parameter returns whatever its reaching stores left in it.
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                {
                    // Ruling C2: a macro's pointer comes from its argument slots, so a temporary argument
                    // dangles (tag set at the call). Through a pointer local the tag does not count.
                    if (!insidePointerSlot && IsCMacroPointerWrapperCall(load->getPointerOperand()))
                    {
                        if (llvm::cast<llvm::CallBase>(load->getPointerOperand())
                                ->getMetadata("cflat.cmacro.pointer.temp") != nullptr)
                            frameLocalPointerReturn = true;
                        if (frameLocalPointerReturn && armJoin != nullptr) frameLocalArmJoin = armJoin;
                        return;
                    }
                    std::vector<llvm::Value*> stored;
                    if (ReachingPointerSlotStores(llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()),
                            load->getParent(), load, stored))
                    {
                        if (!loopBreakMovedStates_.empty())
                            rawRechecks.push_back({ llvm::cast<llvm::AllocaInst>(load->getPointerOperand()),
                                load->getParent(), load, stored });
                        llvm::SaveAndRestore<bool> inside(insidePointerSlot, true);
                        for (llvm::Value* reaching : stored) walkJoinArms(reaching, armJoin, selectedArm);
                        if (frameLocalPointerReturn) frameLocalThroughSlot = true;
                        return;
                    }
                }
                // A call whose every argument it may hand back is proven non-frame returns no frame storage.
                auto* resultCall = llvm::dyn_cast<llvm::CallBase>(value);
                const bool provenNonFrameCall = resultCall != nullptr && CallResultProvenNonFrame(resultCall);
                frameLocalPointerReturn = PointsIntoStackFrame(value)
                    || (!provenNonFrameCall && IsFrameOwnedBorrowingMemberCall(compiler, value));
                if (!frameLocalPointerReturn)
                    if (auto* borrowedCall = llvm::dyn_cast<llvm::CallBase>(value);
                        borrowedCall != nullptr && borrowedCall->getType()->isPointerTy())
                    {
                        bool borrowedResult = compiler->IsAliasValue(borrowedCall);
                        if (!borrowedResult && borrowedCall->getCalledFunction() != nullptr)
                        {
                            std::vector<std::pair<unsigned, unsigned>> borrowedArguments;
                            borrowedResult = compiler->ReturnBorrowedArguments(
                                borrowedCall->getCalledFunction(), borrowedArguments);
                        }
                        // A statement-owned temporary root dangles whatever the callee summary says.
                        bool statementOwnedTempRoot = false;
                        const int borrowKind = CallResultFrameBorrowKind(
                            borrowedCall, compiler, currentFn, nullptr, &statementOwnedTempRoot);
                        frameLocalPointerReturn = statementOwnedTempRoot;
                        if (borrowedResult && !frameLocalPointerReturn && !provenNonFrameCall)
                        {
                            const auto* callee = borrowedCall->getCalledFunction();
                            const auto* symbol = callee != nullptr
                                ? compiler->FindSymbolForFunction(callee) : nullptr;
                            const bool selectedBorrowCall = armJoin != nullptr && selectedArm
                                && !isCflatAliasCall(value)
                                && symbol != nullptr && !symbol->IsCxx
                                && (borrowKind == 1 || borrowKind == 2);
                            frameLocalPointerReturn = (armJoin == nullptr && (borrowKind == 1 || borrowKind == 2))
                                || selectedBorrowCall;
                        }
                    }
                if (frameLocalPointerReturn && armJoin != nullptr)
                    frameLocalArmJoin = armJoin;
                if (!frameLocalPointerReturn && armJoin != nullptr && !insidePointerSlot && isCflatAliasCall(value))
                    cflatAliasJoinArm = true;
            };
            walkJoinArms(returnNV.Primary, nullptr, false);
            // A pointer variable read (`return p;`) is loaded later: resolve its slot as of here.
            std::vector<llvm::Value*> stored;
            if (returnNV.Primary == nullptr && returnNV.TypeAndValue.Pointer && returnNV.FieldName.empty()
                && compiler->builder->GetInsertBlock() != nullptr
                && ReachingPointerSlotStores(llvm::dyn_cast_or_null<llvm::AllocaInst>(returnNV.Storage),
                    compiler->builder->GetInsertBlock(), nullptr, stored))
            {
                if (!loopBreakMovedStates_.empty())
                    rawRechecks.push_back({ llvm::cast<llvm::AllocaInst>(returnNV.Storage),
                        compiler->builder->GetInsertBlock(), nullptr, stored });
                llvm::SaveAndRestore<bool> inside(insidePointerSlot, true);
                for (llvm::Value* reaching : stored) walkJoinArms(reaching, nullptr, false);
                if (frameLocalPointerReturn) frameLocalThroughSlot = true;
            }
        }
        /*
         * A `T[]` return of a fixed array, a row, or an array / view field read (`return m;`,
         * `return m[1];`, `return h.v;`) has no Primary for the walk above: classify its frame
         * root with the NESC store gate's walk (a static, global, heap or parameter root has none).
         */
        std::string frameViewReturnWhat;
        // A `?:` arm already flagged above is named through the same walk (`return k ? m : g;`).
        if ((!frameLocalPointerReturn || !frameLocalArmJoin.empty()) && !cflatAliasJoinArm && !aliasRefReturn
            && assignExpr != nullptr && cxxRefReturnAddr == nullptr && !cxxReferenceResultTernaryJoin
            && (compiler->currentFunctionReturnIsArrayView || returnsDecayedArray
                || (autoReturnSite && returnNV.TypeAndValue.IsArrayView))
            && compiler->builder->GetInsertBlock() != nullptr)
        {
            const FrameViewRoot root = returnFrameViewRoot();
            if (root.Root != nullptr)
            {
                frameLocalPointerReturn = true;
                const std::string local = llvm::isa<llvm::AllocaInst>(root.Root)
                    ? compiler->FindVariableNameByStorage(root.Root) : std::string();
                std::string path = !returnNV.FieldPathText.get().empty() ? returnNV.FieldPathText.get()
                    : !returnNV.FieldName.empty() && !returnNV.CallerName.empty()
                    ? returnNV.CallerName + "." + returnNV.FieldName
                    : CollapsedSourceText(assignExpr);
                if (!root.Via.empty() && root.Via != local && path == local) path = root.Via;
                frameViewReturnWhat = local.empty() ? "a local through '" + path + "'"
                    : path.empty() || path == local ? "'" + local + "'"
                    : "local '" + local + "' through '" + path + "'";
            }
        }
        bool coreUniqueRawReturn = !aliasRefReturn && cxxRefReturnAddr == nullptr
            && compiler->IsCoreUniqueToRawPointer(returnNV, compiler->currentFunctionReturnTV);
        const bool coreUniqueMoveParamReturn = compiler->currentFunctionReturnTV.IsMove
            && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName)
            && compiler->IsMoveOrCoreUniqueValue(returnNV.TypeAndValue)
            && compiler->IsFunctionParameterStorage(returnNV.Storage)
            && !returnNV.IsExplicitMove;
        if (coreUniqueMoveParamReturn)
        {
            CheckMovedValueRead(returnNV, nullptr);
            returnNV.IsExplicitMove = true;
        }
        auto right = coreUniqueRawReturn
            ? compiler->CreateCoreUniqueRawPointerCall(returnNV, compiler->currentFunctionReturnTV)
            : cxxRefReturnAddr != nullptr ? cxxRefReturnAddr
            : (aliasRefReturn ? returnNV.Storage : LoadNamedVariable(returnNV));
        // M6 - `Base* f() { return derivedPtr; }` shifts to the base subobject, the RETURN twin of
        // the declaration-initializer and `=` legs (a no-op for a primary base).
        if (right != nullptr && cxxRefReturnAddr == nullptr && !aliasRefReturn
            && compiler->currentFunctionReturnTV.Pointer
            && LLVMBackend::ArrayDecayedPointer(returnNV.TypeAndValue).Pointer)
            right = compiler->AdjustCxxPointerForStore(
                compiler->currentFunctionReturnTV, returnNV.TypeAndValue, right,
                "the return value");
        const bool owningPointerReturn = compiler->currentFunctionReturnTV.IsUnique
            || (compiler->IsCoreUniqueType(compiler->currentFunctionReturnTV.TypeName)
                && !compiler->currentFunctionReturnTV.Pointer)
            || compiler->currentFunctionReturnTV.IsMove;
        const bool owningValueReturn = !compiler->currentFunctionReturnTV.Pointer
            && compiler->IsOwningValueType(compiler->currentFunctionReturnTV.TypeName)
            && !compiler->IsCopyableType(compiler->currentFunctionReturnTV.TypeName);
        // An `alias` return borrows the slot; only a by-value owning return transfers (T447).
        const bool aliasReturnBorrows = aliasRefReturn || compiler->currentFunctionReturnTV.IsAlias;
        if ((owningPointerReturn || owningValueReturn) && !aliasReturnBorrows
            && RejectImplicitThisFieldConsume(compiler, returnNV, false, errCtx))
            return;
        if (coreUniqueRawReturn)
            returnNV.TypeAndValue = compiler->currentFunctionReturnTV;

        // A pointer-form `unique T*` return was desugared to a core unique<T> value by the
        // declaration parser. Adopt a raw pointer only after proving that this expression owns
        // it; CreateCoreUniqueFromRawPointerCall deliberately treats an unmarked rvalue call as
        // an ownership handoff, which is wrong for a borrowed plain-pointer call result.
        const bool coreUniqueValueReturn = !aliasRefReturn
            && ((!compiler->currentFunctionReturnTV.Pointer
                    && compiler->IsCoreUniqueType(compiler->currentFunctionReturnTV.TypeName))
                || (compiler->currentFunctionReturnTV.Pointer
                    && compiler->currentFunctionReturnTV.IsUnique
                    && !compiler->currentFunctionReturnTV.ElemPointer));
        if (coreUniqueValueReturn && returnNV.IsBorrowed
            && returnNV.RarePtrs.get().ChainedAssignSlot != nullptr
            && IsChainedAssignmentShape(assignExpr))
        {
            if (const auto* slotVar = compiler->FindVariableByStorage(returnNV.RarePtrs.get().ChainedAssignSlot);
                slotVar != nullptr && compiler->ChainSlotReadsAsNamed(*slotVar, right))
            {
                llvm::Value* assignmentValue = right;
                const std::string slotName = returnNV.RareFields.get().ChainedAssignName;
                returnNV = *slotVar;
                returnNV.Primary = slotVar->IsOwning ? assignmentValue : LoadNamedVariable(returnNV);
                returnNV.CallerName = slotName;
            }
        }
        // A moved `??` join returned as unique: null the taken arm on its own predecessor, as the
        // declaration consumer does, or the callee's local dtors free the pointer being returned.
        if (movedUniqueCoalesceReturn && right != nullptr)
            EmitImplicitUniqueFieldMove(returnNV, right, nullptr, {}, assignExpr,
                /*allowOwningGlobalArms*/ true);
        const bool rawPointerReturn = coreUniqueValueReturn
            && right != nullptr && right->getType()->isPointerTy()
            && (returnNV.TypeAndValue.Pointer
                || movedUniqueCoalesceReturn
                || llvm::isa<llvm::ConstantPointerNull>(right));
        if (rawPointerReturn)
        {
            const bool returnedNull = llvm::isa<llvm::ConstantPointerNull>(right);
            if (!returnedNull
                && RejectImplicitThisFieldConsume(compiler, returnNV, false, errCtx))
                return;
            const bool sourceBorrowed = returnNV.IsBorrowed
                || returnNV.IsAliasBorrow
                || returnNV.TypeAndValue.IsAlias
                || returnNV.BorrowsOwnedElement
                || returnNV.BorrowsOwningLocal;
            const bool sourceOwned = compiler->lastCallReturnsOwned
                || compiler->lastOwningResult
                || returnNV.IsOwning
                || returnNV.IsExplicitMove
                || returnNV.TypeAndValue.IsMove
                || compiler->IsOwnedNewTemp(right)
                || compiler->IsOwningPtrTempValue(right)
                || compiler->IsMovedOutPtrValue(right)
                || (!returnNV.CallerName.empty()
                    && compiler->IsVariableOwning(returnNV.CallerName));
            if (!returnedNull && (sourceBorrowed || !sourceOwned))
            {
                const std::string borrowedSourceName = compiler->BorrowedSourceDiagnosticName(returnNV);
                const std::string sourceName = borrowedSourceName.empty() ? retText : borrowedSourceName;
                LogErrorContext(errCtx, std::format(
                    "cannot return borrowed value '{}' as '{}'; the return type owns the "
                    "pointee - use 'new', a move source, or a move-returning call",
                    sourceName.empty() ? "this expression" : sourceName,
                    SpellDiagnosticType(*compiler, compiler->currentFunctionReturnTV)));
            }
            if (returnedNull)
            {
                LLVMBackend::DeclTypeAndValue defaultType;
                static_cast<LLVMBackend::TypeAndValue&>(defaultType) =
                    compiler->currentFunctionReturnTV;
                right = GenerateDefaultValue(defaultType);
            }
            else
            {
                // UNIQRAW: a raw pointer adopted into unique<T> must point at T (or a base of it).
                compiler->RejectImplicitPointeePointerStore(returnNV, compiler->currentFunctionReturnTV);
                auto ctorArg = returnNV;
                ctorArg.Primary = right;
                ctorArg.BaseType = right->getType();
                right = compiler->AdjustCxxPointerForUniqueAdoption(
                    ctorArg, compiler->currentFunctionReturnTV, right, "the return value");
                ctorArg.Primary = right;
                ctorArg.BaseType = right->getType();
                ShapeCoreUniqueCtorArg(
                    compiler, ctorArg, compiler->currentFunctionReturnTV.TypeName, right);
                right = compiler->CreateCoreUniqueFromRawPointerCall(
                    ctorArg, compiler->currentFunctionReturnTV);
                compiler->ConsumeOwnedNewTemp(returnNV.Primary);
            }
            returnNV.TypeAndValue = compiler->currentFunctionReturnTV;
            returnNV.Primary = right;
            returnNV.Storage = nullptr;
            returnNV.CallerName.clear();
            returnNV.FieldName.clear();
            returnNV.IsOwning = true;
            returnNV.IsExplicitMove = false;
        }
        // A conditional of desugared unique<T> values yields the wrapper by value. Unwrap its
        // selected pointee for the existing owning-interface return boxing path.
        if (right != nullptr && returnNV.Storage == nullptr && right->getType()->isStructTy()
            && LendReturnedOwnerAsInterface(errCtx, returnNV, right, aliasRefReturn))
            ownerLentByReturn = true;
        else if (compiler->currentFunctionReturnTV.IsInterface
            && right != nullptr && right->getType()->isStructTy()
            && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName))
        {
            const auto& uniqueData = compiler->GetDataStructure(returnNV.TypeAndValue.TypeName);
            for (size_t i = 0; i < uniqueData.StructFields.size(); i++)
                if (uniqueData.StructFields[i].VariableName == "_p")
                {
                    right = compiler->builder->CreateExtractValue(
                        right, {(unsigned)i}, "unique_return_ptr");
                    aliasedInterfaceOwnerReturn = uniqueData.StructFields[i].IsInterface
                        && SourceIsDanglingAliasBorrow(compiler, returnNV);
                    returnNV.TypeAndValue.TypeName = MangledGenericArgument(
                        *compiler, returnNV.TypeAndValue.TypeName);
                    returnNV.TypeAndValue.IsInterface = uniqueData.StructFields[i].IsInterface;
                    returnNV.TypeAndValue.Pointer = !returnNV.TypeAndValue.IsInterface;
                    returnNV.TypeAndValue.IsMove = true;
                    returnNV.IsOwning = true;
                    compiler->lastOwningResult = true;
                    break;
                }
        }
        // A string LITERAL is a 'const char*', never a 'T*' - the RETURN leg of the same gate the
        // declarator, `=`, brace-init, field-default and argument sites apply.
        const auto& retTV = compiler->currentFunctionReturnTV;
        const bool retFunctionSlot = retTV.IsFunctionPointer || (!retTV.Pointer
            && compiler->GetEncodedClosureType(compiler->ResolveTypeAlias(retTV.TypeName)) != nullptr);
        RejectImplicitPrimitiveToPointer(
            errCtx, retTV, returnNV, right, "return",
            retFunctionSlot ? "the function value" : "the pointer");
        RejectStringLiteralIntoStructPointer(errCtx, compiler->currentFunctionReturnTV, right,
                                             "the return value");
        auto constCheckReturnTV = retTV;
        if (aliasRefReturn && !retTV.IsFunctionPointer
            && compiler->GetEncodedClosureType(compiler->ResolveTypeAlias(retTV.TypeName)) == nullptr)
        {
            constCheckReturnTV.IsAlias = false;
            constCheckReturnTV.Pointer = true;
        }
        // PTRSTORE: `return m;` of a 2-D array into an element pointer is the same store refusal.
        if (right != nullptr && !retFunctionSlot
            && RejectMultiDimArrayElementPointer(errCtx, returnNV.TypeAndValue, constCheckReturnTV,
                returnNV.TypeAndValue.VariableName)) {
        }
        else if (std::string from, to; right != nullptr && !retFunctionSlot
            && compiler->ConversionDiscardsConst(
                right, returnNV.TypeAndValue, constCheckReturnTV, from, to))
            LogErrorContext(errCtx, std::format("cannot return '{}' as '{}': the conversion discards const",
                from, to));
        else if (std::string vfrom, vto; right != nullptr && !retFunctionSlot
            && compiler->ConversionDiscardsVolatile(returnNV.TypeAndValue, constCheckReturnTV, vfrom, vto))
            LogErrorContext(errCtx, std::format("cannot return '{}' as '{}': the conversion discards volatile "
                "qualifier of its pointee", vfrom, vto));
        // Coerce the returned value to the function-pointer return type (thin vs
        // fat): a named function, a thin function<> value, or a fat closure value.
        if (right && returnFnPtrTV.IsFunctionPointer && !encodedAliasReturnSlot)
        {
            // The declared RETURN type is the crossing here: it cannot adopt an inferred sink,
            // so a consuming closure leaving through it must spell the sink.
            int lostSink = compiler->FindLostClosureSinkParam(returnFnPtrTV, returnNV.TypeAndValue);
            if (lostSink >= 0)
                LogErrorContext(errCtx, compiler->DescribeLostClosureSink(
                    returnFnPtrTV, (size_t)lostSink, "the declared return type"));
            right = compiler->CoerceToFuncPtrReturn(right, returnFnPtrTV, returnNV);
        }
        ProcessPlusPlus();

        /*
         * VOID-ness of the `ret` operand and of the function must agree, or the module
         * verifier rejects the whole module with no source location at all. C keeps exactly
         * one crossing legal - `void f() { return g(); }` on a VOID g - which evaluates the
         * call for its effects and then returns nothing; right is nulled so the CreateRetVoid
         * at the bottom emits it, while every flush below still runs for the argument temps.
         * Only a PROVEN mismatch is rejected. An 'auto' return type is emitted against an i64
         * PLACEHOLDER and unified after the body, so its LLVM return type answers nothing -
         * the void-typed expression is still proven, but the message must say 'auto'.
         */
        bool autoReturn = compiler->IsAutoReturnCaptureActive();
        bool abiReturnsValue = compiler->currentFunctionAbiRecipe.hasLowering
            && compiler->currentFunctionAbiRecipe.retSlot.kind != LLVMBackend::AbiSlot::Direct;
        bool fnReturnsVoid = !autoReturn && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()->isVoidTy() && !abiReturnsValue;
        // Void-ness reaches here two ways. A void CALL is a void-typed value. A void CLOSURE call
        // and a `(void)` cast both yield no LLVM value at all, so their void-ness rides the
        // NamedVariable instead (`int f() { return g(); }` on a `Lambda<void()>` g). The
        // NamedVariable arm resolves through `using V = void;` - the mirror of the call-site
        // gate, which would otherwise see the alias spelling and hand a null operand to the ret.
        bool returnExprIsVoid =
            (right != nullptr && right->getType()->isVoidTy())
            || (right == nullptr && !returnNV.TypeAndValue.Pointer
                && compiler->ResolveTypeAlias(returnNV.TypeAndValue.TypeName) == "void");
        if (fnReturnsVoid && returnExprIsVoid)
        {
            right = nullptr;
        }
        else if (autoReturn && returnExprIsVoid)
        {
            // Auto inference treats `return voidExpr;` exactly like bare `return;`: both
            // contribute a void site. Do not retain a void CallInst as the captured value,
            // because finalization replaces a null site with CreateRetVoid.
            right = nullptr;
        }
        else if (fnReturnsVoid && right != nullptr)
        {
            // A lambda that no function<>/Lambda<> context reached has "void" as an INFERRED
            // fallback, not a declaration - saying it "returns void" would be false. This
            // LogErrorContext throws, so the specialized wording wins over the general one.
            if (lambdaReturnInferredFn_ != nullptr
                && lambdaReturnInferredFn_ == compiler->currentFunction)
                LogErrorContext(errCtx, std::format(
                    "cannot infer the return type of lambda '{}': its body returns a value "
                    "but no 'function<...>' or 'Lambda<...>' type reaches it here; bind the "
                    "lambda to a typed variable or parameter and call it through that",
                    lambdaReturnInferredName_));
            LogErrorContext(errCtx,
                "cannot return a value from a function whose return type is 'void' - "
                "drop the value ('return;'), or declare a non-void return type");
        }
        else if (returnExprIsVoid)
        {
            LogErrorContext(errCtx, std::format(
                "cannot return a 'void' expression from a function that returns '{}' - "
                "the expression produces no value; call it as a statement and return a value",
                autoReturn ? "auto" : CurrentReturnTypeSpelling(compiler)));
        }

        // Keep representation-changing return paths below (string wrapping, interface boxing,
        // closure coercion) intact, but reject scalar/aggregate crossings that Upconvert cannot
        // repair before they become a locationless LLVM return-type verifier failure.
        if (!autoReturn && right != nullptr && compiler->currentFunction != nullptr)
        {
            auto* returnTy = compiler->currentFunction->getReturnType();
            if (abiReturnsValue)
                returnTy = compiler->currentFunctionAbiRecipe.retSlot.structTy;
            auto* stringTy = llvm::StructType::getTypeByName(*compiler->context, "string");
            const bool cxxClassReturn = compiler->IsCxxRecord(
                compiler->currentFunctionReturnTV.TypeName);
            const std::string targetType = compiler->currentFunctionReturnTypeName;
            const std::string sourceType = returnNV.TypeAndValue.TypeName;
            const bool distinctCxxClassSource = !returnNV.TypeAndValue.Pointer
                && !sourceType.empty() && compiler->IsCxxRecord(sourceType)
                && compiler->IsCxxRecord(targetType)
                && compiler->ResolveTypeAlias(sourceType) != compiler->ResolveTypeAlias(targetType);
            // A C++ record pointer or nullptr reaches a register-returned class's converting ctor.
            const bool pointerCtorSource = compiler->IsCxxTriviallyCopyableRecord(targetType)
                && ((returnNV.TypeAndValue.Pointer
                     && (returnNV.TypeAndValue.ValuePointerDepth() == 1
                         || returnNV.TypeAndValue.ValuePointerDepth() == 2)
                     && compiler->IsCxxRecord(sourceType))
                    || (sourceType.empty() && right->getType()->isPointerTy()
                        && returnNV.JoinClassPointeeDepth == 1
                        && compiler->IsCxxRecord(returnNV.JoinClassPointee))
                    || LLVMBackend::IsCxxNullTypedArgument(returnNV));
            if (cxxClassReturn && returnTy->isStructTy()
                && (distinctCxxClassSource || pointerCtorSource
                    || (!right->getType()->isStructTy() && !right->getType()->isPointerTy()
                        && compiler->IsCxxTriviallyCopyableRecord(targetType))))
            {
                auto* convertedSlot = compiler->CreateAlloca(returnTy);
                auto convertedSource = returnNV;
                std::string refusal;
                compiler->SetCurrentDebugLocation(errCtx->getStart()->getLine());
                const auto verdict = ConvertThroughCxxReturnCtor(
                    compiler, convertedSource, returnNV, assignExpr, targetType, convertedSlot,
                    refusal, TopLevelMoveExpression(assignExpr) != nullptr);
                if (verdict == LLVMBackend::CxxConvertingCtorResult::Converted)
                {
                    right = compiler->builder->CreateLoad(returnTy, convertedSlot);
                    returnNV.TypeAndValue = compiler->currentFunctionReturnTV;
                    returnNV.Primary = right;
                    returnNV.Storage = convertedSlot;
                }
                else if (verdict == LLVMBackend::CxxConvertingCtorResult::Refused)
                    LogErrorContext(errCtx, std::format(
                        "cannot return C++ class '{}' from this expression; {}",
                        compiler->DisplayCxxClassName(targetType), refusal));
            }
            bool aggregateFromScalar = returnTy->isStructTy() && returnTy != stringTy
                && !cxxClassReturn
                && !right->getType()->isStructTy() && !right->getType()->isPointerTy();
            bool scalarFromPointer = returnTy->isIntegerTy() && right->getType()->isPointerTy();
            if (aggregateFromScalar || scalarFromPointer)
            {
                // An unnamed pointer that is a string literal (a char array global) spells as 'char*'.
                auto* literal = llvm::dyn_cast<llvm::GlobalVariable>(right);
                const bool stringLiteral = scalarFromPointer && literal != nullptr
                    && literal->getValueType()->isArrayTy()
                    && literal->getValueType()->getArrayElementType()->isIntegerTy(8);
                const std::string valueSpelling = !returnNV.TypeAndValue.TypeName.empty()
                    ? SpellType(*compiler, returnNV.TypeAndValue)
                    : stringLiteral ? std::string("char*")
                    : std::string("this expression");
                LogErrorContext(errCtx, std::format(
                    "cannot return a value of type '{}' from a function that returns '{}'",
                    valueSpelling, CurrentReturnTypeSpelling(compiler)));
            }
        }

        /*
         * A '?:' join of concrete implementer pointers carries no NamedVariable
         * TypeName, so the interface-return upcast further down cannot see a class
         * to box and a bare `ptr` would reach the `ret`. Box each arm in its own
         * branch HERE - before the ownership and dangle checks - so every one of
         * them inspects the fat pointer, exactly as they already do for the
         * `return c ? (x as I) : (y as I);` spelling. The helper bails to nullptr
         * for anything that is not a pointer '?:' targeting this interface, so the
         * normal path is untouched; it only reports an armFailure for a join that
         * genuinely targets the interface and cannot be boxed, which today reaches
         * the verifier as a raw type mismatch with no source location.
         */
        if (auto* fatTy = compiler->GetFatPtrType();
            right != nullptr && fatTy != nullptr && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == fatTy
            && right->getType()->isPointerTy()
            && !returnNV.TypeAndValue.IsInterface
            && (ReturnUpcastStructName(returnNV).empty()
                || compiler->FindNullCoalesceJoin(right) != nullptr
                || llvm::isa<llvm::PHINode>(right)))
        {
            std::string ternaryArmFailure;
            std::string joinSpelling = "?:";
            bool ternaryArmNotOwned = false;
            const std::string& ifaceName = compiler->currentFunctionReturnTypeName;
            if (auto* fat = UpcastPointerJoinToInterface(
                    right, ifaceName, &ternaryArmFailure, &joinSpelling,
                    compiler->currentFunctionReturnsOwned, &ternaryArmNotOwned))
            {
                // Each class-pointer arm gets the verdict `return arm;` gets (worst arm wins).
                RefuseInterfaceReturnPointerRoot(errCtx, right, BoxedStructNameOfFatValue(fat, compiler), ifaceName,
                    false, true);
                right = fat;
            }
            else if (ternaryArmNotOwned)
                LogErrorContext(errCtx, "function declares 'move' return type but returned expression is not owned - value must come from 'new', a move parameter, or another move-returning function");
            else if (!ternaryArmFailure.empty())
                LogErrorContext(errCtx, std::format(
                    "cannot convert '{}' arm to interface '{}': {}",
                    joinSpelling,
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName }),
                    ternaryArmFailure));
        }

        // String ownership transfer (runtime-bit model). Classify the returned
        // value once, before the owned-return flags below are cleared.
        //  - A whole string LOCAL read (its NamedVariable.Storage is an alloca, not
        //    a field/element GEP) that does not itself borrow an owned field is
        //    MOVED to the caller by CreateReturnCall (which zeroes the source), so
        //    its OWNED bit must stay set.
        //  - A genuinely-owned temp / new / owned call result keeps its bit too.
        //  - Anything else returned by a plain (non-`move`) string function is a
        //    BORROW of a location someone else owns (a field/element read such as
        //    list.get's `return _data[i]`, or a local that borrows an owned field).
        //    Clear the OWNED bit so the caller's always-run string destructor does
        //    not free a buffer the real owner still holds.
        bool returnExprOwned = compiler->IsOwningValue(right)
            || compiler->lastCallReturnsOwned
            || compiler->lastOwningResult
            || returnNV.IsOwningString;
        bool returnIsWholeLocal = returnNV.FieldName.empty()
            && returnNV.Storage != nullptr
            && llvm::isa<llvm::AllocaInst>(returnNV.Storage)
            && !returnNV.BorrowsOwnedString
            && !returnNV.IsRangeForBorrow;
        // A direct call result carries an authoritative runtime OWNED bit: the callee
        // already cleared it for a borrow return (list.get's `return _data[i]`) or left
        // it set for an owned return (`return "k" + s;`). Re-clearing here would orphan
        // a buffer the caller must free - the leak in `return makeOwned();`. Genuine
        // borrows are loads from storage (field/element GEP), never a CallInst.
        bool returnIsCallResult = right != nullptr && compiler->IsProducedTempValue(right);
        // A borrow string PARAMETER (`string echo(string s){return s;}`) has an
        // alloca Storage so it looks like a movable whole-local, but the frame does
        // not own its buffer - returning it must clear the OWNED bit so the caller
        // gets a BORROW, not a second owner of the caller's buffer (double-free).
        bool returnIsBorrowStringParam =
            compiler->IsBorrowStringParamStorage(returnNV.Storage);
        bool clearReturnedStringBorrowBit =
            NamedVarIsString(returnNV)
            && !returnExprOwned
            && (!returnIsWholeLocal || returnIsBorrowStringParam)
            && !returnIsCallResult;
        // Same borrow classification for a STRUCT taken from a collection the
        // function does not own (e.g. `alias T get` returning `_data[i]`). The
        // shallow copy handed back carries the OWNED bit of every owning string
        // (or nested-struct) field; a copy that escapes alias compile-time tracking
        // - notably a for-in loop variable - is destructed and would free buffers
        // the container still owns. Clear those field bits so any such destruct is
        // a no-op (the container keeps its single owner). A whole-local move-out or
        // a `move`-returning function keeps its bits so ownership transfers.
        bool clearReturnedStructBorrowBits =
            right != nullptr && right->getType()->isStructTy()
            && !NamedVarIsString(returnNV)
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName)
            && !compiler->currentFunctionReturnsOwned
            && !returnExprOwned
            && !returnIsWholeLocal
            && !returnIsCallResult;

        // SINKOWN A4: a global's address is a Constant (`ret ptr @gv`), so only a null constant, or a
        // literal feeding a 'move string' return (copied into the owned string), is exempt.
        const bool lambdaWholeLocalReturn = returnIsWholeLocal && compiler->currentFunction != nullptr
            && compiler->currentFunction->hasFnAttribute("cflat-lambda-invoker");
        if (compiler->currentFunctionReturnsOwned && right != nullptr && !lambdaWholeLocalReturn
            && !(llvm::isa<llvm::Constant>(right)
                && (llvm::isa<llvm::ConstantPointerNull>(right)
                    || compiler->currentFunctionReturnTV.TypeName == "string"))
            && right->getType()->isPointerTy())
        {
            bool returnIsOwned = compiler->IsOwningValue(right)
                || compiler->CoalesceArmsOwned(right, true)
                || compiler->lastCallReturnsOwned
                || compiler->lastOwningResult;
            // A `move` of a BORROW sets lastOwningResult like any real transfer, so
            // the test above passes it; the ledger is the surviving provenance.
            std::string returnedBorrowOrigin;
            if (compiler->IsMovedBorrowedPtrValue(right, &returnedBorrowOrigin))
            {
                // `move <origin>` is the remedy only when the value IS the parameter
                // (possibly copied). Through a FIELD it names a different object.
                std::string remedy = compiler->IsMovedBorrowedThroughField(right)
                    ? std::format("Move the FIELD itself once '{}' is owned here, or "
                                  "drop 'move' from the return type.",
                                  returnedBorrowOrigin)
                    : std::format("Declare the source parameter 'move {}' to take "
                                  "ownership, or drop 'move' from the return type.",
                                  returnedBorrowOrigin);
                LogErrorContext(errCtx, std::format(
                    "function declares a 'move' return type, but the returned expression "
                    "moves a value that only borrows through parameter '{}' - the move "
                    "nulls this frame's copy while the caller still owns the pointee, so "
                    "the caller would free it twice. {}",
                    returnedBorrowOrigin, remedy));
            }
            if (!returnIsOwned)
                LogErrorContext(errCtx, "function declares 'move' return type but returned expression is not owned - value must come from 'new', a move parameter, or another move-returning function");
        }

        // Same ownership rule as above, widened to BY-VALUE STRUCT returns. A
        // borrowed by-value struct parameter is not owned, so handing it back as a
        // 'move' result makes the caller a second owner of the same unique pointee.
        // A 'move S' struct-VALUE return is deliberately not `currentFunctionReturnsOwned`
        // (see the NOTE on ComputeReturnsOwned), so key off the declared return type.
        if (compiler->currentFunctionReturnTV.IsMove
            && !compiler->currentFunctionReturnTV.Pointer
            && right != nullptr
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName)
            && IsBorrowedStructParameter(compiler, returnNV.CallerName))
        {
            LogErrorContext(errCtx, "function declares 'move' return type but returned expression is not owned - value must come from 'new', a move parameter, or another move-returning function");
        }

        // Plain 'return h' of a 'move' owning-struct PARAMETER copies its owning bits
        // into the caller's return slot without releasing the parameter, so both the
        // returned value and the expiring parameter free the same storage (double-free).
        // An explicit 'return move h' detaches the source (returnExprOwned, empty
        // CallerName), so it is not flagged. An owned LOCAL returned plain transfers
        // correctly and is not a parameter, so it is excluded too.
        if (compiler->currentFunctionReturnTV.IsMove
            && !compiler->currentFunctionReturnTV.Pointer
            && right != nullptr
            && !returnExprOwned
            && IsMoveOwningStructParameter(compiler, returnNV.CallerName))
        {
            LogErrorContext(errCtx, std::format(
                "cannot return 'move' parameter '{}' by a plain 'return' - it copies the "
                "parameter's owning fields without releasing it, so both the returned value "
                "and the expiring parameter free the same storage (double-free). Write "
                "'return move {}' to transfer ownership to the caller.",
                returnNV.CallerName, returnNV.CallerName));
        }

        // `return new T();` where the declared return type is the VALUE struct 'T'.
        // The operand is a 'T*' against a struct return type - LLVM rejects the
        // module with no source location, so diagnose it here instead.
        if (right != nullptr && returnNV.TypeAndValue.Pointer
            && compiler->currentFunction != nullptr
            && (compiler->currentFunction->getReturnType()->isStructTy()
                || (!compiler->currentFunctionReturnTV.Pointer
                    && compiler->ReturnsViaNativeSret(compiler->currentFunctionReturnTypeName)))
            && !returnNV.TypeAndValue.TypeName.empty()
            && returnNV.TypeAndValue.TypeName == compiler->currentFunctionReturnTypeName)
        {
            LogErrorContext(errCtx, std::format(
                "cannot return pointer '{}' from a function declared to return value type '{}' - "
                "declare the return type '{}*' (or 'move {}*' to transfer ownership to the caller), "
                "or dereference the pointer to return a copy.",
                SpellType(*compiler, returnNV.TypeAndValue),
                CurrentReturnTypeSpelling(compiler),
                CurrentReturnTypeSpelling(compiler),
                CurrentReturnTypeSpelling(compiler)));
        }

        if (ReturnLeaksOwnershipIntoInterface(right, compiler, returnNV.IsPointerArithmeticResult))
        {
            if (returnNV.IsPointerArithmeticResult)
            {
                LogErrorContext(errCtx, std::format(
                    "returning a heap object boxed into interface '{}' from a non-'move' function "
                    "may leak because the caller cannot see ownership. Pointer arithmetic may "
                    "produce an interior pointer that cannot be safely treated as an owned "
                    "interface object. Return a borrow rooted in a longer-lived owner, or return "
                    "the original owner through an ownership-carrying pointer type.",
                    CurrentReturnTypeSpelling(compiler)));
            }
            else
                LogErrorContext(errCtx, std::format(
                    "returning a heap object boxed into interface '{}' from a non-'move' function "
                    "transfers ownership the caller cannot see - it will leak. Declare the return "
                    "type 'move {}' so the caller knows to 'delete' it.",
                    CurrentReturnTypeSpelling(compiler),
                    CurrentReturnTypeSpelling(compiler)));
        }

        // A FRESH ALLOCATION handed back through a BARE pointer return type gives the
        // caller no signal that it owns the result, so a forgotten 'delete' is a silent
        // leak. Require the intent to be explicit: 'move T*' transfers ownership (the
        // caller adopts with `unique T* x = f();`), 'alias T*' opts out of ownership
        // tracking and the caller frees by hand. Scoped to the DIRECT `return new T();`
        // form - indirect provenance (`T* h = new T(); return h;`) is not tracked here.
        if (assignExpr != nullptr && AsDirectNew(assignExpr) != nullptr
            && compiler->currentFunctionReturnTV.Pointer
            && !compiler->currentFunctionReturnTV.IsMove
            && !compiler->currentFunctionReturnTV.IsAlias
            && !compiler->currentFunctionReturnsOwned
            && !compiler->currentFunctionReturnIsArrayView
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()->isPointerTy())
        {
            bool lambdaInvoker = compiler->currentFunction != nullptr
                && compiler->currentFunction->getName().contains("__lambda_");
            if (lambdaInvoker)
            {
                LogErrorContext(errCtx, std::format(
                    "returning a fresh allocation from a lambda with the bare pointer return type '{}*' "
                    "gives the caller no ownership signal - declare a named function with return type "
                    "'move {}*' and call it from the lambda, or use a named function with return type "
                    "'alias {}*' for manual ownership",
                    CurrentReturnBaseTypeSpelling(compiler),
                    CurrentReturnBaseTypeSpelling(compiler),
                    CurrentReturnBaseTypeSpelling(compiler)));
            }
            else LogErrorContext(errCtx, std::format(
                "returning a fresh allocation from a function whose return type is the bare "
                "pointer '{}*' gives the caller no signal that it owns the result - a forgotten "
                "'delete' is a silent leak. Declare the return type 'move {}*' to transfer "
                "ownership to the caller (which adopts it with 'unique {}* x = f();'), or "
                "'alias {}*' to opt out of ownership tracking and manage the lifetime by hand.",
                CurrentReturnBaseTypeSpelling(compiler), CurrentReturnBaseTypeSpelling(compiler),
                CurrentReturnBaseTypeSpelling(compiler), CurrentReturnBaseTypeSpelling(compiler)));
        }

        // The mirror image: an INTERFACE VALUE returned from a function whose declared
        // return type is not that interface (e.g. a `View*` factory whose body now
        // returns an `IView`). The ret operand would be a fat pointer against a
        // pointer return type - LLVM module verification fails with no source location.
        if (right != nullptr && compiler->GetFatPtrType() != nullptr
            && right->getType() == compiler->GetFatPtrType()
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() != compiler->GetFatPtrType())
        {
            LogErrorContext(errCtx, std::format(
                "cannot return interface value '{}' from a function declared to return '{}' - "
                "declare the return type as the interface (e.g. 'move {}')",
                returnNV.TypeAndValue.TypeName.empty() ? "<interface>"
                    : SpellType(*compiler, returnNV.TypeAndValue),
                CurrentReturnTypeSpelling(compiler),
                returnNV.TypeAndValue.TypeName.empty() ? "<interface>"
                    : SpellType(*compiler, returnNV.TypeAndValue)));
        }

        /*
         * BORROW PROVENANCE for this function's callers: does EVERY pointer return read a live
         * `unique` FIELD? A `return nullptr;` owns nothing and is NEUTRAL, exactly as a provably
         * null join arm is. Recorded here, where the return's binding still carries the field
         * flags; consumed at the call site, where the result becomes a borrow of that field.
         */
        if (compiler->builder != nullptr && compiler->builder->GetInsertBlock() != nullptr
            && !(right != nullptr && llvm::isa<llvm::ConstantPointerNull>(right)))
        {
            bool returnsCoreUniqueAsRawPointer =
                compiler->IsCoreUniqueToRawPointer(returnNV, compiler->currentFunctionReturnTV);
            bool returnsCoreUniqueValue = !returnNV.TypeAndValue.Pointer
                && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName);
            bool provesFieldBorrow = IsUniqueFieldRead(returnNV)
                && (returnNV.TypeAndValue.Pointer || returnsCoreUniqueAsRawPointer
                    || returnsCoreUniqueValue);
            compiler->RecordUniqueFieldBorrowReturn(
                compiler->builder->GetInsertBlock()->getParent(), provesFieldBorrow,
                provesFieldBorrow ? DescribeUniqueFieldOwner(returnNV) : std::string());
        }

        // Bond return check: bonded value may only be returned if all its sources
        // are 'bond' parameters of the current function (not locals).
        auto checkBondSources = [&](const std::vector<std::string>& sources, bool closure) {
            for (const auto& source : sources)
            {
                auto funcArg = compiler->GetFunctionArgument(source);
                if (funcArg.GetValue() == nullptr || !funcArg.TypeAndValue.IsBond)
                    LogErrorContext(errCtx, std::format("returning bonded value whose source '{}' is not a 'bond' parameter - bonded values cannot escape their source's scope{}",
                        source, closure ? compiler->BondedCopyHint({ source }) : std::string()));
            }
        };
        auto checkBondedReturn = [&](auto&& self,
                const LLVMBackend::NamedVariable& value) -> void {
            if (value.IsBonded)
                checkBondSources(value.RareFields.get().BondedSources,
                    value.TypeAndValue.TypeName == "__closure_fat_ptr");
            if (value.IsTupleLiteral)
                for (const auto& element : value.RareFields.get().TupleLiteralElements)
                    self(self, element);
        };
        checkBondedReturn(checkBondedReturn, returnNV);
        if (compiler->lastCallIsBonded)
            checkBondSources(compiler->lastCallBondedSources,
                returnNV.TypeAndValue.TypeName == "__closure_fat_ptr");

        // Returning an owning field of a by-value temp (`return makeToken().text;`).
        if (returnNV.FromOwningTempField
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName))
        {
            // A `move`-temp OWNS the field: move it out as the return value (Phase B).
            // Keep the owned bit (ownership transfers to the caller) and zero the source
            // field so the temp's full-dtor (FlushOwnedStructTemps below) skips it. Works
            // for string, struct, and array-element fields. An ALIAS temp is still rejected.
            // POINTER fields are excluded here as at the two sibling implied-move sites:
            // the aggregate-zero store below emits IR that crashes codegen on one.
            if (returnNV.MovableTempField && right != nullptr
                && !returnNV.TypeAndValue.Pointer
                && !(llvm::isa<llvm::ArrayType>(returnNV.RarePtrs.get().MoveTempStructType)
                    && returnNV.TypeAndValue.TypeName == "string")
                && right->getType() == returnNV.BaseType)
            {
                clearReturnedStringBorrowBit = false;
                // Same exclusion for a moved-out owning STRUCT field (e.g.
                // `return makeOuterTok(n).inner;`): the buffer's ownership transfers
                // to the caller, so its owning-field bits must stay set, not be
                // cleared as a borrow - clearing would orphan the buffer (leak).
                clearReturnedStructBorrowBits = false;
                compiler->ClearMovableTempField(returnNV.RarePtrs.get().MoveTempStructType,
                    returnNV.RarePtrs.get().MoveTempStructAlloca, returnNV.RarePtrs.get().MoveTempFieldIndex, right->getType(),
                    returnNV.TernaryTempAlreadyRegistered);
            }
            // A `string` field is returned by IMPLICIT COPY instead (see
            // AdoptImplicitStringTempCopy); the reject stays for every other owning type.
            else if (returnNV.TypeAndValue.TypeName == "string"
                && AdoptImplicitStringTempCopy(returnNV, right, errCtx))
            {
                // The copy owns its buffer, so the returned value must keep its owned bit.
                clearReturnedStringBorrowBit = false;
            }
            else
            {
                LogErrorContext(errCtx, std::format(
                    "cannot return '{}.{}' taken from a temporary; its buffer is owned elsewhere and "
                    "would be freed. Use '.copy()' for an independent copy.",
                    returnNV.OwningStructName, returnNV.FieldName));
            }
        }

        // Same escape with a dtor-LESS pointee, which the type-name gate above
        // cannot see. After it, so a dtor-bearing pointee keeps its wording.
        // A returned address into an owning temp is claimed instead (see EmitReturnExpression).
        GuardOwningTempUniqueFieldEscape(returnNV, "the return value", errCtx, /*storeSite*/ false);

        // Returning a whole `alias` (borrow) value from a non-`alias` function hands
        // the caller a value whose always-run destructor frees a buffer the real owner
        // still holds. Allowed only when the function itself is declared `alias` (the
        // borrow passes through). `.copy()` makes an independent owned value. `string`
        // and closures carry a runtime owned bit that clears on borrow return. Bonded
        // closures still need a return copy when the caller retains the source.
        // A borrow can only dangle when the caller could destruct it: a pointer (the
        // pointee is freed) or an owning value type (its destructor frees buffers the
        // real owner still holds). An alias of a primitive or a POD struct hands back a
        // plain value copy with nothing to free - e.g. `dict<string,u64>.get(k)`.
        // PointsToAliasBorrow is the address-of form: `&rows.get(0)` is storable, but handing it
        // across the return boundary from a non-alias function is the escape this rejects.
        // A root that is an alias-borrow LOCAL excuses a borrowed POINTER (per the ruling, `&` over
        // an alias lvalue is a plain borrowed pointer) or a value with nothing to free. It does NOT
        // excuse an OWNING value type: that hands the caller a second destructor for the same
        // buffers, unless the indirect-owning-lvalue arm below rewrites it into an owned copy/move.
        const bool aliasBorrowRootExcused = returnNV.RootIsAliasBorrowLocal
            && (returnNV.TypeAndValue.Pointer
                || !compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName)
                || (right != nullptr && assignExpr != nullptr
                    && right->getType()->isStructTy()
                    && !returnNV.FromOwningTempField
                    && !returnNV.IsClosureValueCapture
                    && ReturnSourceIsIndirectOwningLvalue(returnNV, right)));
        if (frameLocalPointerReturn)
        {
            const std::string what = !frameViewReturnWhat.empty() ? frameViewReturnWhat
                : frameLocalThroughSlot && !returnNV.CallerName.empty()
                ? "a local through '" + returnNV.CallerName + "'"
                : frameLocalThroughSlot ? std::string("a local through a pointer variable")
                : !returnNV.CallerName.empty()
                ? "'" + returnNV.CallerName + "'"
                : frameLocalArmJoin == "??" ? std::string("a '??' arm")
                : !frameLocalArmJoin.empty() ? std::string("a '?:' arm")
                : std::string("this value");
            LogErrorContext(errCtx, std::format("cannot return the address of {}: it points into "
                "this function's own frame and would dangle once the function returns (an 'alias' "
                "return does not change that). Return a pointer into caller-owned, global or heap "
                "storage instead.", what));
        }
        else if (!rawRechecks.empty())
        {
            // A loop around this return may still add a reaching frame store: recheck at body end.
            const std::string what = !returnNV.CallerName.empty()
                ? "a local through '" + returnNV.CallerName + "'" : std::string("a local through a pointer variable");
            RecordReachingSlotRechecks(rawRechecks, errCtx, std::format("cannot return the address of {}: it "
                "points into this function's own frame and would dangle once the function returns (an 'alias' "
                "return does not change that). Return a pointer into caller-owned, global or heap "
                "storage instead.", what), {}, nullptr, true);
        }
        if (!frameLocalPointerReturn && !compiler->currentFunctionReturnTV.IsAlias
            && !cxxReferenceResultTernaryJoin
            && (((SourceIsDanglingAliasBorrow(compiler, returnNV) || aliasedInterfaceOwnerReturn
                    || returnNV.PointsToAliasBorrow)
                 && !aliasBorrowRootExcused)
                || cflatAliasJoinArm))
        {
            std::string aliasName = returnNV.CallerName.empty()
                ? SpellType(*compiler, returnNV.TypeAndValue) : returnNV.CallerName.get();
            // A '?:' join carries no type name of its own; spell the return type.
            if (aliasName.empty())
                aliasName = SpellType(*compiler, compiler->currentFunctionReturnTV);
            const auto& returnedType = returnNV.TypeAndValue.TypeName.empty()
                ? compiler->currentFunctionReturnTV : returnNV.TypeAndValue;
            // Steer to '.copy()' only when the type has one; otherwise to the owner.
            if (compiler->IsCopyableType(compiler->ResolveTypeAlias(returnedType.TypeName)))
                LogErrorContext(errCtx, std::format(
                    "cannot return an 'alias' value '{}'; it borrows storage it does not own and "
                    "would dangle. Declare the function 'alias', or use '.copy()' for an owned copy.",
                    aliasName));
            else
                LogErrorContext(errCtx, std::format(
                    "cannot return an 'alias' value '{}'; it borrows storage it does not own and "
                    "would dangle. Declare the function 'alias', or return the value it borrows from "
                    "('{}' cannot be copied).", aliasName, SpellType(*compiler, returnedType)));
        }

        // Same hazard through a suppressed (mixed) '?:' join of an owning-value
        // struct: the caller adopts and destroys bits a live borrow still owns.
        // An `alias` function passes the borrow through, exactly as above.
        if (!compiler->currentFunctionReturnTV.IsAlias)
            RejectNonOwningStructJoinStore(right, compiler->currentFunctionReturnTypeName,
                                           "a return slot", errCtx);

        // The allocation alignment of an over-aligned `new T[n]` is not in the element
        // type, so the caller recovers it only when the RETURN TYPE declares the same
        // `alignas(_, N)` clause (threaded to the caller via lastCallReturnsAllocAlign).
        // A matching clause is allowed; a missing/mismatched one would free the block
        // wrong. (Alignment carried by the TYPE returns freely, untagged, as in C++.)
        if (returnNV.AllocAlignment > LLVMBackend::kDefaultNewAlign
            && compiler->currentFunctionReturnTV.AllocAlignValue != returnNV.AllocAlignment)
        {
            if (compiler->currentFunctionReturnTV.AllocAlignValue == 0)
                LogErrorContext(errCtx, std::format(
                    "cannot return the over-aligned buffer '{}' ('new T[n] alignas(0, {})'): that "
                    "alignment is a property of the allocation, not of the type, so the caller cannot "
                    "recover it from the return type and would free the block as an ordinary "
                    "allocation. Declare the return type 'alignas(0, {})' so the block alignment is "
                    "recorded, or over-align the ELEMENT TYPE instead.",
                    returnNV.CallerName.empty() ? SpellType(*compiler, returnNV.TypeAndValue)
                                                : returnNV.CallerName.get(),
                    returnNV.AllocAlignment, returnNV.AllocAlignment));
            else
                LogErrorContext(errCtx, std::format(
                    "allocation alignment mismatch on return: the return type is declared "
                    "'alignas(0, {})' but the returned buffer was allocated {}-aligned. The two must "
                    "agree so the caller frees with the correct alignment.",
                    compiler->currentFunctionReturnTV.AllocAlignValue, returnNV.AllocAlignment));
        }

        /*
         * Returning a closure read from a FIELD / ELEMENT (`return p->get;`), the
         * mirror of the decl-init clone. A whole-variable closure local returns by
         * move (its storage is handed to the caller and its dtor suppressed), but a
         * field read has no such transfer: the raw TAGGED OWNED env would be handed
         * to the caller while the struct still owns it, and both free it. Clone so
         * the caller gets an independent env; a `move` source already transferred.
         */
        if (right != nullptr
            && right->getType()->isStructTy()
            && returnNV.TypeAndValue.TypeName == "__closure_fat_ptr"
            && !returnNV.TypeAndValue.IsMove
            && returnNV.Storage != nullptr
            && !llvm::isa<llvm::AllocaInst>(returnNV.Storage)
            && !llvm::isa<llvm::GlobalVariable>(returnNV.Storage))
        {
            LLVMBackend::NamedVariable srcNV;
            srcNV.Storage  = returnNV.Storage;
            srcNV.BaseType = compiler->GetClosureFatPtrType();
            srcNV.TypeAndValue.TypeName = "__closure_fat_ptr";
            if (auto* cloned = compiler->CreateOverloadedFunctionCall("copy", { srcNV }))
                right = cloned;
        }

        /*
         * Returning a lambda body's unpacked BY-VALUE capture of an owning value type. The
         * closure ENV owns that buffer and its cleanup fn frees it exactly once, so the local
         * is only a borrow (IsClosureValueCapture, set at the capture unpack). Handing it back
         * raw makes the caller a second owner of the env's buffer - or, once the owned bit is
         * cleared, a borrower of storage the env may free first. Copy so the caller gets an
         * independent owner, which is what `.copy()` did by hand. An `alias` function passes
         * the borrow through deliberately, and a `move` source already transferred.
         */
        if (right != nullptr
            && returnNV.IsClosureValueCapture
            && !returnNV.TypeAndValue.IsMove
            && !compiler->currentFunctionReturnTV.IsAlias
            && returnNV.Storage != nullptr
            && right->getType()->isStructTy()
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName))
        {
            LLVMBackend::NamedVariable srcNV;
            srcNV.Storage  = returnNV.Storage;
            srcNV.BaseType = right->getType();
            srcNV.TypeAndValue.TypeName = returnNV.TypeAndValue.TypeName;
            if (auto* copied = compiler->CreateOverloadedFunctionCall("copy", { srcNV }))
            {
                right = copied;
                // The copy is a fresh buffer nobody else owns, so the caller must own it: a
                // FIELD read (`() => box.s`) classified as a borrow above and would leak it.
                clearReturnedStringBorrowBit = false;
                clearReturnedStructBorrowBits = false;
            }
        }

        /*
         * Returning a `string` read through a BY-REFERENCE capture (`() => box.s`). The OUTER
         * frame owns that buffer and destroys it when its scope closes, so handing the caller the
         * borrow returns freed bytes (an empty string under MallocScribble). Deep-copy and keep
         * the OWNED bit, exactly as the by-value-capture arm above does for the env's buffer. The
         * non-string owning field of such a capture is rejected earlier as an `alias` return, and
         * an `alias` function passes the borrow through deliberately.
         */
        if (right != nullptr
            && returnNV.IsClosureRefCapture
            && !returnNV.TypeAndValue.IsMove
            && !compiler->currentFunctionReturnTV.IsAlias
            && NamedVarIsString(returnNV)
            && right->getType() == llvm::StructType::getTypeByName(*compiler->context, "string"))
        {
            right = compiler->EmitOwnedStringDeepCopy(right);
            clearReturnedStringBorrowBit = false;
        }

        /*
         * Returning a fixed-array `string` element (`return dst[0];`). The frame destroys the
         * array on the way out, so handing the caller the element's own {ptr,len,owned} pair both
         * double-freed the buffer (rc 133) and left the caller reading freed bytes - a WRONG VALUE,
         * not merely a double free. Deep-copy so the caller owns an independent buffer, and keep
         * the OWNED bit set (the borrow classification above would otherwise clear it and leak the
         * copy). An `alias` function passes the borrow through deliberately. Representation-gated
         * on both halves: the `%string` named type on the value and on the function's return type.
         */
        if (right != nullptr
            && !compiler->currentFunctionReturnTV.IsAlias
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()
                == llvm::StructType::getTypeByName(*compiler->context, "string")
            && (IsOwningArrayStringElementRead(returnNV, right)
                // A string field of a `T[]` view element (`return sv[0].name;`): the slot's
                // buffer belongs to the owner, which the frame may destroy first.
                || (returnNV.IsViewElement && ReadsSlotDirectly(right) && !returnNV.TypeAndValue.IsMove
                    && !returnNV.TypeAndValue.Pointer && !returnNV.IsAliasBorrow
                    && right->getType() == llvm::StructType::getTypeByName(*compiler->context, "string"))))
        {
            right = compiler->EmitOwnedStringDeepCopy(right);
            clearReturnedStringBorrowBit = false;
        }

        /*
         * Returning a whole `string` ELEMENT borrowed from a container (`return fields.get(0);`).
         * The accessor hands back an `alias` view of a buffer the container owns, so the caller
         * was left reading freed bytes the moment the container was cleared - a silent wrong
         * value. Copy, and keep the OWNED bit so the caller owns the copy. An `alias` function
         * passes the borrow through deliberately.
         */
        if (right != nullptr
            && !compiler->currentFunctionReturnTV.IsAlias
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()
                == llvm::StructType::getTypeByName(*compiler->context, "string")
            && IsImplicitCopyableStringTemp(returnNV)
            && AdoptImplicitStringTempCopy(returnNV, right, errCtx))
        {
            clearReturnedStringBorrowBit = false;
        }

        // A range-for variable is a borrow held in a reusable local slot. Returning that slot
        // must copy the current element before the collection's frame-local storage is destroyed.
        if (right != nullptr && returnNV.IsRangeForBorrow
            && !compiler->currentFunctionReturnTV.IsAlias
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()
                == llvm::StructType::getTypeByName(*compiler->context, "string")
            && returnNV.TypeAndValue.TypeName == "string")
        {
            right = compiler->EmitOwnedStringDeepCopy(right);
            clearReturnedStringBorrowBit = false;
        }

        if (right != nullptr && returnNV.IsRangeForBorrow
            && !compiler->currentFunctionReturnTV.IsAlias
            && !NamedVarIsString(returnNV)
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName))
        {
            right = EmitCopyableOwnerCopy(returnNV, right, errCtx);
            clearReturnedStructBorrowBits = false;
        }

        // `return w;` of a borrowed by-value COPYABLE owner param: the caller keeps its value, so
        // hand out a copy exactly like `T t = w; return t;` (a bit-copy had two owners, rc 133).
        if (right != nullptr && right->getType()->isStructTy()
            && !compiler->currentFunctionReturnTV.IsAlias
            && !NamedVarIsString(returnNV)
            && returnNV.FieldName.empty()
            && !returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.IsMove
            && !returnNV.CallerName.empty()
            && returnNV.TypeAndValue.TypeName == compiler->currentFunctionReturnTypeName
            && ((returnNV.TypeAndValue.TypeName != "__closure_fat_ptr"
                 && !compiler->IsEncodedClosureType(returnNV.TypeAndValue.TypeName))
                || !returnNV.IsBonded)
            && compiler->IsDataStructure(returnNV.TypeAndValue.TypeName)
            && compiler->IsOwningValueType(returnNV.TypeAndValue.TypeName)
            && compiler->IsCopyableType(returnNV.TypeAndValue.TypeName)
            && !compiler->IsCxxRecord(returnNV.TypeAndValue.TypeName)
            && !compiler->IsForeignNontrivialCxxClass(returnNV.TypeAndValue.TypeName)
            && IsBorrowedStructParameter(compiler, returnNV.CallerName)
            && returnNV.Storage != nullptr
            && returnNV.Storage == compiler->ScopedLocalOrArgumentStorage(returnNV.CallerName))
        {
            right = EmitCopyableOwnerCopy(returnNV, right, errCtx);
            clearReturnedStructBorrowBits = false;
        }

        /*
         * Returning an owning FIELD PATH or fixed-array ELEMENT (`return w.b;`). The six store
         * arms consume such a source through ClassifyOwningAssignSource; the return path had no
         * such arm at all, so it copied the field's bits and left the field live - the returned
         * value and the still-live struct both owned the same pointee (rc 133). Take the SAME
         * decision here: a copyable owner COPIES (source stays live), a non-copyable owner MOVES
         * by zeroing the source lvalue. An `alias` function passes the borrow through.
         */
        if (right != nullptr && assignExpr != nullptr
            && right->getType()->isStructTy()
            && !compiler->currentFunctionReturnTV.IsAlias
            && !returnNV.FromOwningTempField
            && !returnNV.IsClosureValueCapture
            && ReturnSourceIsIndirectOwningLvalue(returnNV, right))
        {
            AssignSourceKind kind;
            llvm::Value* toReturn = ClassifyOwningAssignSource(
                right, returnNV.TypeAndValue.TypeName, returnNV.TypeAndValue.IsMove, errCtx, kind);
            // The same guard the six store arms run after their classify: consuming a field of a
            // borrowed by-value parameter nulls only the callee's copy of it (double free).
            // q11 point 2: the same rule the store arms apply - returning an owning value out of
            // a global / `static` local consumes storage that is never re-initialized, so the
            // next call reads it empty. Explicit `move` remains the sanctioned spelling.
            if (kind != AssignSourceKind::Move
                || !RejectConsumeOfBorrowedByValueParamField(compiler, returnNV, errCtx))
            if (kind != AssignSourceKind::Move
                || !RejectImplicitConsumeOfOutlivingOwner(
                        compiler, returnNV, returnNV.TypeAndValue.IsMove, errCtx))
            {
                if (kind == AssignSourceKind::Move)
                    compiler->builder->CreateStore(
                        llvm::ConstantAggregateZero::get(toReturn->getType()), returnNV.Storage);
                right = toReturn;
                // The value is this frame's to hand over now; the borrow classification computed
                // above would otherwise clear its owning bits and orphan the pointee.
                clearReturnedStructBorrowBits = false;
                clearReturnedStringBorrowBit = false;
            }
        }

        /*
         * `return g;` / `return sv;` of a whole global or `static` local: the storage outlives the
         * call, so the caller gets the copy `T x = g;` makes (with the source's own storage, as the
         * declaration copy passes it), or the implicit consume is refused. Nothing is zeroed.
         */
        if (right != nullptr && assignExpr != nullptr
            && right->getType()->isStructTy()
            && !compiler->currentFunctionReturnTV.IsAlias
            && !returnNV.FromOwningTempField
            && !returnNV.IsClosureValueCapture
            && ReturnSourceIsOutlivingWholeOwner(returnNV))
        {
            // An interface value has no copy: it is refused like any other non-copyable owner.
            if (!returnNV.TypeAndValue.IsInterface && compiler->IsCopyableType(returnNV.TypeAndValue.TypeName))
            {
                right = EmitCopyableOwnerCopy(returnNV, right, errCtx);
                clearReturnedStructBorrowBits = false;
                clearReturnedStringBorrowBit = false;
            }
            else
                RejectImplicitConsumeOfOutlivingOwner(compiler, returnNV, false, errCtx);
        }

        /*
         * Returning an owning `string` FIELD of a struct that dies with this frame
         * (`B b; b.s = "ab" + "cd"; return b.s;`). The borrow classification above hands the
         * caller the field's {ptr,len} while the frame's destructor frees that buffer, so the
         * caller read back an empty string - a SILENT wrong value, not an abort. A global or
         * `static` root is the same: a later write to the field frees it under the caller.
         * Deep-copy so the caller owns an independent buffer. Gated on the borrow classification still being
         * live, which is what keeps the temp-field, closure-capture and fixed-array-element arms
         * above (each of which already took responsibility) from copying a second time.
         */
        if (right != nullptr
            && clearReturnedStringBorrowBit
            && !compiler->currentFunctionReturnTV.IsAlias
            && !returnNV.TypeAndValue.IsMove
            && !returnNV.FieldName.empty()
            && returnNV.Storage != nullptr
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType()
                == llvm::StructType::getTypeByName(*compiler->context, "string")
            && right->getType() == llvm::StructType::getTypeByName(*compiler->context, "string")
            && (FieldPathRootIsFrameLocal(returnNV.Storage)
                || llvm::isa<llvm::GlobalVariable>(llvm::getUnderlyingObject(returnNV.Storage, 0))))
        {
            right = compiler->EmitOwnedStringDeepCopy(right);
            clearReturnedStringBorrowBit = false;
        }

        // Clear flags consumed by the return check.
        compiler->lastOwningResult = false;
        compiler->lastAllocAlignment = 0;
        compiler->lastCallReturnsAllocAlign = 0;
        compiler->lastCallReturnsOwned = false;
        compiler->lastCallIsBonded = false;
        compiler->lastCallBondByAddress = false;
        compiler->lastCallBondedSources.clear();
        // The returned value (e.g. the final string of `return a + b + c;`)
        // is moved to the caller - drop it from the temporary cleanup list
        // so we do not free a buffer the caller now owns. Any other owned-
        // string intermediates of the return expression must be freed before
        // the ret terminates the block.
        /*
         * `return x` initializes the return object under the ASSIGNMENT rules, so a class value
         * with an IMPLICIT conversion operator converts here exactly as an initializer does.
         * BEFORE the ledger below: the class temporary is NOT what the caller receives, so it
         * must stay registered and be destroyed here rather than unregistered as the result.
         */
        bool returnConvertedByOperator = false;
        if (right != nullptr && right->getType()->isStructTy()
            && !compiler->currentFunctionReturnTypeName.empty())
        {
            LLVMBackend::TypeAndValue retDest;
            retDest.TypeName = compiler->currentFunctionReturnTypeName;
            // SPENUM3: `return c;` into a scoped enum return type converts like an initializer (clang).
            // LogError throws: the guard closes the gate on every exit path.
            struct ScopedEnumOpen
            {
                LLVMBackend* backend;
                explicit ScopedEnumOpen(LLVMBackend* b) : backend(b) { ++backend->scopedEnumTargetOpen; }
                ~ScopedEnumOpen() { --backend->scopedEnumTargetOpen; }
            } scopedEnumOpen(compiler);
            llvm::Value* converted =
                compiler->ConvertViaImplicitConversionOperator(right, retDest, &returnNV);
            if (converted != nullptr)
            {
                right = converted;
                returnConvertedByOperator = true;
            }
        }

        // A function value's result may own its buffer (its owned bit tells): the caller gets it as it is.
        const bool returnedPendingString = compiler->IsPendingOwnedStringTemp(right);
        compiler->UnregisterOwnedStringTemp(right);
        compiler->FlushOwnedStringTemps();
        // Same for a returned closure literal (`return () => {...};`): the closure
        // env is moved to the caller, so drop it from the temp list before flushing
        // or we would free an env the caller now owns (double free on its teardown).
        compiler->UnregisterOwnedClosureTemp(right);
        compiler->FlushOwnedClosureTemps();
        // Owning temp whose field was extracted in the return expr (returning an OWNING
        // field is rejected upstream, so this never frees a buffer the caller now owns).
        if (!returnConvertedByOperator)
        {
            compiler->UnregisterOwnedStructTemp(returnNV.Storage);
            if (returnNV.Primary == compiler->lastCxxRetValue_)
                compiler->UnregisterOwnedStructTemp(compiler->lastCxxRetTemp_);
            // `return c ? T(1) : (d ? mk() : x)`: the returned arm's temp goes to the caller.
            compiler->HandOverJoinedOwnedTemps(returnNV.Primary);
        }
        compiler->FlushOwnedStructTemps();
        // Borrow returns: hand the caller a non-owning copy (see the classification
        // above). Done after the temp-flush so the unregister logic above still sees
        // the original loaded value; a borrow is never a registered owned temp.
        // A `move string` function keeps the bit: whatever it returns is the caller's.
        if (clearReturnedStringBorrowBit && !returnedPendingString && !compiler->currentFunctionReturnsOwned)
            right = compiler->ClearStringOwnedBit(right);
        else if (clearReturnedStructBorrowBits)
            right = compiler->ClearStructOwnedBits(right, returnNV.TypeAndValue.TypeName);
        // Pass the returned local's storage so a by-value struct return whose
        // full-destructor frees members (e.g. owned string fields) moves
        // ownership to the caller instead of being destructed here. The struct
        // return value is materialized field-wise (and a struct read leaves
        // Storage null, keeping the value in Primary), so resolve the alloca by
        // name - CreateReturnCall's LoadInst-based detection cannot see it.
        llvm::Value* retStorage = returnNV.Storage;
        if (retStorage == nullptr && !returnNV.CallerName.empty())
            retStorage = compiler->FindVariableStorage(returnNV.CallerName).Storage;
        if (returnConvertedByOperator)
            retStorage = nullptr;

        // Interface return upcast. When the function's declared return type is an
        // interface (LLVM { ptr vtable, ptr data } fat pointer), box a concrete
        // implementer here - mirroring the assignment/parameter upcast. Without
        // this the `ret` operand is a bare pointer and module verification fails.
        // An operand that is ALREADY a fat pointer still enters when its data half
        // is this frame's storage (`return sq as IShape;`): the boxing happened
        // upstream, but the dangle it creates is this path's to reject.
        std::string interfaceReturnStructName;
        llvm::AllocaInst* returnedFatFrameSlot =
            right != nullptr && right->getType() == compiler->GetFatPtrType()
                ? FrameLocalDataOfFatValue(right) : nullptr;
        if (right != nullptr && returnedFatFrameSlot == nullptr
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == compiler->GetFatPtrType()
            && right->getType() == compiler->GetFatPtrType())
        {
            if (const auto* box = compiler->FindInterfaceBoxByFatValue(right);
                box != nullptr && box->DataPointer != nullptr)
                RefuseInterfaceReturnPointerRoot(errCtx, box->DataPointer, box->SourceClassName,
                    compiler->currentFunctionReturnTypeName);
        }
        /*
         * DEFERRED existential check for the shape the walk above cannot see:
         * `IShape r = loc as IShape; return r;` arrives here as a plain load of
         * r's slot, with returnedFatFrameSlot null (the walk stops at loads by
         * design). Record the slot now - the answer is resolved once this
         * function's body is fully lowered and its CFG is complete
         * (RunInterfaceReturnDangleCheck, called from the same hook as
         * RunNullDerefDataflow), not here.
         */
        if (right != nullptr && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == compiler->GetFatPtrType()
            && right->getType() == compiler->GetFatPtrType()
            && returnedFatFrameSlot == nullptr)
        {
                // A '?:' / phi join is judged arm by arm: each load arm is a plain return of its slot.
                std::vector<llvm::Value*> fatArms{ right };
                std::unordered_set<llvm::Value*> armSeen{ right };
                for (size_t i = 0; i < fatArms.size() && fatArms.size() < 64; ++i)
                {
                    llvm::SmallVector<llvm::Value*, 2> next;
                    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(fatArms[i]))
                        for (llvm::Value* in : phi->incoming_values()) next.push_back(in);
                    else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(fatArms[i]))
                        next = { sel->getTrueValue(), sel->getFalseValue() };
                    for (llvm::Value* arm : next)
                        if (armSeen.insert(arm).second) fatArms.push_back(arm);
                }
                for (llvm::Value* arm : fatArms)
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm))
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(
                            load->getPointerOperand()->stripPointerCasts()))
                    {
                        // T522: classify interface call results feeding the slot (through slot
                        // copies) now, while the owning locals they may borrow are in scope.
                        std::vector<llvm::AllocaInst*> slots{ slot };
                        std::unordered_set<const llvm::Value*> seenSlots{ slot };
                        for (size_t i = 0; i < slots.size() && i < 32; ++i)
                            for (llvm::User* user : slots[i]->users())
                            {
                                auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                                if (store == nullptr || store->getPointerOperand()->stripPointerCasts() != slots[i])
                                    continue;
                                llvm::Value* stored = store->getValueOperand();
                                if (llvm::isa<llvm::CallBase>(stored) && stored->getType() == compiler->GetFatPtrType())
                                {
                                    std::vector<LLVMBackend::DeferredCallBorrow> deferred;
                                    const int borrowKind = CallResultFrameBorrowKind(
                                        stored, compiler, compiler->currentFunction, &deferred);
                                    compiler->fatCallBorrowKinds_[stored] = borrowKind;
                                    if (borrowKind == 0 && !deferred.empty())
                                    {
                                        auto [frame, alias] = DeferredInterfaceReturnTexts(
                                            *compiler, std::string(), compiler->currentFunctionReturnTypeName);
                                        compiler->RecordDeferredReturnBorrow(std::move(deferred), std::move(frame),
                                            std::move(alias), errCtx->getStart()->getLine(),
                                            errCtx->getStart()->getCharPositionInLine(),
                                            UnprovenInterfaceReturnText(*compiler, compiler->currentFunctionReturnTypeName));
                                    }
                                }
                                else if (auto* copied = llvm::dyn_cast<llvm::LoadInst>(stored))
                                    if (auto* from = llvm::dyn_cast<llvm::AllocaInst>(
                                            copied->getPointerOperand()->stripPointerCasts());
                                        from != nullptr && seenSlots.insert(from).second)
                                        slots.push_back(from);
                            }
                        compiler->RecordPendingReturnDangleCheck(
                            slot, load, static_cast<int>(errCtx->getStart()->getLine()),
                            static_cast<int>(errCtx->getStart()->getCharPositionInLine()),
                            compiler->currentFunctionReturnTypeName);
                    }
        }
        // ZEROTRIP: an interface returned from a local may hold what an owning local frees: walked at body end.
        if (right != nullptr && right->getType() == compiler->GetFatPtrType() && returnedFatFrameSlot == nullptr
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == compiler->GetFatPtrType())
            DeferOwnerBorrowReturnCheck(errCtx, right, retStorage, DeferredInterfaceReturnTexts(
                *compiler, std::string(), compiler->currentFunctionReturnTypeName).second);
        // A heap box made from a produced class temp has no caller to free it: a non-'move'
        // return of such an owning local is refused, as its stack box was.
        if (right != nullptr && right->getType() == compiler->GetFatPtrType()
            && compiler->currentFunction != nullptr && !compiler->currentFunctionReturnsOwned
            && returnNV.Storage != nullptr)
            if (const auto* owner = compiler->FindVariableByStorage(returnNV.Storage);
                owner != nullptr && owner->OwnsProducedInterfaceBox)
                LogInterfaceReturnDangle(errCtx, BoxedStructNameOfFatValue(right, compiler),
                                         compiler->currentFunctionReturnTypeName);
        // A '?:' / '??' over a local owner lends an object that is freed before the caller sees it.
        if (std::unordered_set<llvm::Value*> visited; right != nullptr && right->getType() == compiler->GetFatPtrType()
            && !aliasRefReturn && !compiler->currentFunctionReturnTV.IsMove && ValueReadsFrameOwner(right, visited))
            LogFrameOwnerReturnedAsInterface(errCtx, returnNV.CallerName);
        // T522: an interface produced by a non-'move' call borrows that call's pointer arguments.
        if (right != nullptr && !ownerLentByReturn && returnedFatFrameSlot == nullptr && llvm::isa<llvm::CallBase>(right)
            && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == compiler->GetFatPtrType()
            && right->getType() == compiler->GetFatPtrType())
        {
            const std::string& ifaceName = compiler->currentFunctionReturnTypeName;
            std::vector<LLVMBackend::DeferredCallBorrow> deferred;
            PointerValueRootKind rootKind = PointerRootKindDeferring(right, compiler, deferred);
            const bool unproven = TakeUnprovenPointerRoot();
            if (rootKind != PointerValueRootKind::FrameLocal && rootKind != PointerValueRootKind::AliasOfOwnedLocal
                && !deferred.empty())
            {
                auto [frame, alias] = DeferredInterfaceReturnTexts(
                    *compiler, BoxedStructNameOfFatValue(right, compiler), ifaceName);
                compiler->RecordDeferredReturnBorrow(std::move(deferred), std::move(frame), std::move(alias),
                    errCtx->getStart()->getLine(), errCtx->getStart()->getCharPositionInLine(),
                    UnprovenInterfaceReturnText(*compiler, ifaceName));
            }
            if (rootKind == PointerValueRootKind::FrameLocal)
                LogInterfaceReturnDangle(errCtx, BoxedStructNameOfFatValue(right, compiler), ifaceName, unproven);
            else if (rootKind == PointerValueRootKind::AliasOfOwnedLocal)
                LogErrorContext(errCtx, std::format(
                    "cannot return a borrow of a local owner as interface '{}' - the "
                    "owning local is freed when this function returns and a borrow "
                    "cannot outlive its owner; return the owning local itself "
                    "('return t;' from a 'move' function) or a heap object",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
        }
        if (auto* fatTy = compiler->GetFatPtrType();
            right != nullptr && fatTy != nullptr && compiler->currentFunction != nullptr
            && compiler->currentFunction->getReturnType() == fatTy
            && ((right->getType() != fatTy && !returnNV.TypeAndValue.IsInterface)
                || returnedFatFrameSlot != nullptr))
        {
            const std::string& ifaceName = compiler->currentFunctionReturnTypeName;
            std::string structName = ReturnUpcastStructName(returnNV);

            if (returnedFatFrameSlot != nullptr)
            {
                // Already boxed against this frame's storage. The implements/shape
                // checks below cannot apply (the operand is no longer the class),
                // and returnNV describes the fat pointer rather than what was boxed
                // - so name the class from the vtable the value carries, or say
                // nothing about it when no single class answers.
                LogInterfaceReturnDangle(errCtx, BoxedStructNameOfFatValue(right, compiler), ifaceName);
            }
            else if (!structName.empty() && !compiler->StructImplementsInterface(structName, ifaceName))
            {
                LogErrorContext(errCtx, std::format("'{}' does not implement interface '{}'",
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = structName }),
                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
            }
            else if (!structName.empty()
                     && RejectPointerShapedInterfaceUpcast(
                            errCtx, returnNV.TypeAndValue, ifaceName))
            {
                // Diagnosed: a pointer/view-shaped binding cannot carry the vtable.
                // Empty body only because LogErrorContext throws; otherwise this
                // must not fall through to CreateReturnCall with an unboxed ptr.
            }
            else if (!structName.empty())
            {
                if (returnNV.TypeAndValue.Pointer)
                {
                    // A pointer into this frame (a frame array / by-value struct element or
                    // field) or a borrow of an owning local is freed at return: refuse. Only
                    // provable roots refuse; an undecided root is accepted as before.
                    if (right->getType()->isPointerTy() && !llvm::isa<llvm::Constant>(right))
                    {
                        // `&hp->first` folds to `hp` in IR (field 0): a member address of an owning local
                        // is still a borrow of it. `&t[0]` is not a member access and stays a move.
                        auto addressOfMemberShape = [&]() {
                            antlr4::tree::ParseTree* node = assignExpr;
                            CFlatParser::UnaryExpressionContext* unary = nullptr;
                            while (node != nullptr)
                            {
                                if (auto* candidate = RuleAs<CFlatParser::UnaryExpressionContext>(node);
                                    candidate != nullptr && candidate->unaryOperator() != nullptr)
                                {
                                    unary = candidate;
                                    break;
                                }
                                if (node->children.size() != 1) return false;
                                node = node->children[0];
                            }
                            if (unary == nullptr || unary->unaryOperator()->getText() != "&"
                                || unary->castExpression() == nullptr)
                                return false;
                            std::function<bool(CFlatParser::AssignmentExpressionContext*)> isMemberExpression;
                            std::function<bool(CFlatParser::UnaryExpressionContext*)> isMemberLvalue =
                                [&](CFlatParser::UnaryExpressionContext* candidate) {
                                    if (candidate == nullptr) return false;
                                    if (auto* postfix = candidate->postfixExpression())
                                    {
                                        if (!postfix->memberNameToken().empty()) return true;
                                        auto* primary = postfix->primaryExpression();
                                        return primary != nullptr && primary->expression() != nullptr
                                            && isMemberExpression(primary->expression()->assignmentExpression());
                                    }
                                    return candidate->unaryOperator() != nullptr
                                        && candidate->castExpression() != nullptr
                                        && candidate->castExpression()->unaryExpression() != nullptr
                                        && isMemberLvalue(candidate->castExpression()->unaryExpression());
                                };
                            isMemberExpression = [&](CFlatParser::AssignmentExpressionContext* expression) {
                                antlr4::tree::ParseTree* nested = expression;
                                while (nested != nullptr)
                                {
                                    if (auto* candidate = RuleAs<CFlatParser::UnaryExpressionContext>(nested))
                                        return isMemberLvalue(candidate);
                                    if (nested->children.size() != 1) return false;
                                    nested = nested->children[0];
                                }
                                return false;
                            };
                            return unary->castExpression()->unaryExpression() != nullptr
                                && isMemberLvalue(unary->castExpression()->unaryExpression());
                        };
                        RefuseInterfaceReturnPointerRoot(errCtx, right, structName, ifaceName,
                            addressOfMemberShape());
                    }
                    // Concrete implementer pointer: defer the boxing to
                    // CreateReturnCall so the owning local's scope-exit free is
                    // suppressed (ownership moves to the caller).
                    interfaceReturnStructName = structName;
                }
                else
                {
                    // Concrete implementer VALUE: the interface fat pointer must
                    // carry a data pointer that outlives this call. A by-value
                    // local lives in this frame, so boxing it would return a
                    // dangling pointer. Reject with a clear diagnostic steering to
                    // a heap allocation (rather than emitting UB / a verifier dump).
                    LogInterfaceReturnDangle(errCtx, structName, ifaceName);
                }
            }
            else if (llvm::isa<llvm::Constant>(right) && right->getType()->isPointerTy())
            {
                // `return nullptr;` for an interface return -> null fat pointer.
                right = llvm::ConstantAggregateZero::get(fatTy);
            }
            else if (right->getType()->isPointerTy())
            {
                // Backstop against a raw pointer reaching the module verifier.
                // Any nameless pointer expression (`c + 0`) gets here, not just a join.
                LogErrorContext(errCtx, std::format(
                    "cannot convert this expression to interface '{}': its concrete "
                    "class cannot be determined; bind it to a local variable of the "
                    "class type first", SpellType(*compiler,
                        LLVMBackend::TypeAndValue{ .TypeName = ifaceName })));
            }
        }

        // A `move` interface return hands the object to the caller: no arm may name outliving storage.
        if (right != nullptr && assignExpr != nullptr && compiler->currentFunctionReturnTV.IsInterface
            && compiler->currentFunctionReturnTV.IsMove && !compiler->currentFunctionReturnTV.IsAlias)
            if (const std::string refusal = CheckMoveInterfaceReturnSources(assignExpr, right);
                !refusal.empty())
                LogErrorContext(errCtx, refusal);

        // Derived-interface -> parent-interface RETURN (`IElement f(){ IButton b = ...;
        // return b; }`). The returned value is already a fat pointer, but a derived
        // vtable is not layout-compatible with the parent's once field-offset slots
        // exist, so rebuild it through the typedesc chain - the same rebox the
        // assignment and call-argument paths do. A same-interface return is a no-op.
        // The ownership checks above are untouched: they fire on a returned concrete
        // POINTER (the boxing case), which this is not.
        if (auto* fatTy = compiler->GetFatPtrType();
            right != nullptr && fatTy != nullptr && right->getType() == fatTy)
        {
            // A '?:' result carries no NamedVariable TypeName; fall back to the
            // per-value ledger a ternary join stamps (PropagateFatInterfaceJoin).
            std::string srcIface = compiler->ResolveFatInterfaceSrcName(right,
                returnNV.TypeAndValue.IsInterface ? returnNV.TypeAndValue.TypeName : std::string());
            right = compiler->ReboxInterfaceIfNeeded(
                right, srcIface, compiler->currentFunctionReturnTypeName);
        }

        if (auto* rawCountOut = compiler->CurrentRawArrayReturnCountArgument())
        {
            llvm::Value* count = ReturnedRawArrayCount(returnNV, right);
            compiler->builder->CreateStore(
                count != nullptr ? count : compiler->builder->getInt64(-1), rawCountOut);
        }

        // An 'auto' return is typed as a lambda's is (LAMRET), before the temps below are flushed. A value
        // return is probed only where it can disagree with a pointer one, which the backend refuses.
        LLVMBackend::TypeAndValue autoType;
        llvm::Value* autoCount = nullptr;
        const bool autoPointerValue = autoReturnSite && right != nullptr && right->getType()->isPointerTy();
        if (autoReturnSite && right != nullptr && !returnExprIsVoid
            && (autoPointerValue || compiler->FirstAutoNamedPointerSite() != nullptr))
            autoType = ProbedReturnType(returnNV, right, assignExpr);
        // A one-dimensional fixed array decays, as in C++; a local one is refused as a frame address.
        if (autoPointerValue && !autoType.IsArrayView && autoType.ConstArraySize > 0
            && autoType.Rare.get().ConstInnerDimensions.empty() && !autoType.TypeName.empty())
        {
            autoType.PointerDepth = autoType.ValuePointerDepth() + 1;
            autoType.Pointer = true;
            autoType.ElemPointer = autoType.PointerDepth >= 2;
            autoType.ConstArraySize = 0;
        }
        // `b ? p + 1 : p` with no name for p: read as bytes it would step into the middle of an element.
        auto joinsUnnamedOffset = [&](llvm::Value* value) {
            for (llvm::Value* arm : compiler->JoinArmValues(value))
                if (auto* step = llvm::dyn_cast_or_null<llvm::GEPOperator>(arm);
                    step != nullptr && !step->getResultElementType()->isIntegerTy(8))
                    return true;
            return false;
        };
        if (autoPointerValue)
        {
            const auto* first = compiler->FirstAutoNamedPointerSite();
            const ProbedOwners owners = ProbedValueOwners(right);
            if (!autoType.IsArrayView && autoType.ConstArraySize > 0)
                LogErrorContext(errCtx, "'auto' return: a fixed array cannot be returned by value; "
                    "return a pointer to its elements");
            else if (owners.Fresh && owners.Borrowed)
                LogErrorContext(errCtx, std::format("'auto' return: {}", kMixedOwnerReturn));
            else if (autoType.IsFunctionPointer && autoType.Rare.get().FuncPtrReturnTypeName.empty())
                LogErrorContext(errCtx, "'auto' return: the signature of this function value cannot be "
                    "inferred; give the function a written return type");
            else if (autoType.TypeName.empty() && !autoType.IsFunctionPointer && joinsUnnamedOffset(right))
                LogErrorContext(errCtx, "'auto' return: this return's type has no name; "
                    "give the function a written return type");
            else if (first != nullptr && !autoType.TypeName.empty() && autoType.TypeName != "nullptr"
                && !compiler->SameInferredReturnType(first->Type, autoType))
                LogErrorContext(errCtx, std::format("'auto' return: {}", compiler->InferredReturnMismatch(
                    compiler->SpellInferredReturnType(autoType), compiler->SpellInferredReturnType(first->Type))));
            if (compiler->ReturnCarriesRawArrayCount(autoType))
                autoCount = ReturnedRawArrayCount(returnNV, right);
            // Callers pass the count slot after the `...` arguments, so storing into it would crash.
            if (autoCount != nullptr && compiler->autoReturnCapture->Function->isVarArg())
                LogErrorContext(errCtx, "'auto' return: a variadic function cannot return a counted array; "
                    "allocate it in a function without '...'");
        }

        {
            // Pointer temps the operand consumed (`(new T(x))->m()`) die before the ret, after the
            // value is computed; the other ledgers were flushed above. `right` itself is kept.
            auto ptrMark = compiler->MarkOwnedTemps();
            ptrMark.Ptrs = returnOwnedTempMark.Ptrs;
            ptrMark.NewPtrs = returnOwnedTempMark.NewPtrs;
            // A returned address INTO a temp (`return &(new T(x))->f;`) keeps that temp alive.
            if (right != nullptr && right->getType()->isPointerTy())
            {
                llvm::SmallVector<const llvm::Value*, 4> bases;
                llvm::getUnderlyingObjects(right, bases);
                for (const llvm::Value* base : bases)
                    compiler->UnregisterOwnedPtrTemp(const_cast<llvm::Value*>(base));
            }
            // A scalar result can never carry a temp's address, so only a pointer-bearing
            // result keeps the temps whose address may flow into it.
            const bool preserveReturned = right != nullptr
                && compiler->TypeHoldsPointer(right->getType());
            compiler->FlushOwnedTempsSince(ptrMark, right, nullptr, preserveReturned);
            compiler->FlushConditionalPtrTempsSince(returnOwnedTempMark.Ptrs, preserveReturned, right);
        }
        compiler->RejectImplicitPointeePointerStore(
            returnNV, compiler->currentFunctionReturnTV);
        // `return move x` of a whole native value local: copy out, zero-fill x, and let x's
        // destructor run on the zero state like clang's moved-from object (ruling 2026-10-31).
        bool returnSourceZeroFilled = false;
        llvm::Value* movedSourceSlot = retStorage;
        if (movedSourceSlot == nullptr && returnNV.CallerName.empty())
            if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(right))
                movedSourceSlot = load->getPointerOperand();
        if (right != nullptr && movedSourceSlot != nullptr
            && (retStorage == nullptr || retStorage == returnNV.Storage)
            && assignExpr != nullptr
            // AUTOPTR: an 'auto' return of a unique<T> local moves it out, as `return move u;` does.
            && (TopLevelMoveExpression(assignExpr) != nullptr
                || (compiler->IsAutoReturnCaptureActive() && !returnNV.CallerName.empty()
                    && compiler->IsCoreUniqueType(returnNV.TypeAndValue.TypeName)))
            && !returnNV.TypeAndValue.Pointer && !returnNV.TypeAndValue.ElemPointer
            && returnNV.TypeAndValue.TypeName != "string"
            && llvm::isa<llvm::StructType>(right->getType()))
        {
            const std::string& tn = returnNV.TypeAndValue.TypeName;
            const auto* declared = llvm::isa<llvm::AllocaInst>(movedSourceSlot)
                ? compiler->FindDeclaredTypeAndValueForStorage(movedSourceSlot) : nullptr;
            if (declared != nullptr && !declared->Pointer && !declared->ElemPointer
                && declared->ConstArraySize == 0 && declared->TypeName == tn
                && !compiler->IsCxxRecord(tn) && !compiler->HasForeignNontrivialCxxField(tn)
                && !compiler->IsForeignNontrivialCxxClass(tn)
                && compiler->GetOrCreateFullDestructor(tn) != nullptr)
            {
                compiler->ZeroMovedSource(movedSourceSlot, right->getType());
                returnSourceZeroFilled = true;
            }
        }
        // OWNRET: a raw pointer return of a value that a still-live owning local holds (`unique T* o =
        // new T(); T* q = o; return q;`) dangles: that local's destructor runs at this return.
        if (right != nullptr && (compiler->currentFunctionReturnTV.Pointer || autoPointerResult))
        {
            const std::string message = std::format(
                "cannot return a borrow of a local owner as '{}' - the owning local is freed "
                "when this function returns and a borrow cannot outlive its owner; return the "
                "owning local itself ('return t;' from a 'move' function) or a heap object",
                autoReturnSite ? compiler->SpellInferredReturnType(autoType)
                    : SpellType(*compiler, compiler->currentFunctionReturnTV));
            DeferOwnerBorrowReturnCheck(errCtx, right, retStorage, message);
        }
        compiler->CreateReturnCall(right, retStorage, interfaceReturnStructName,
                                   returnNV.TypeAndValue.IsUnsignedInteger() != -1,
                                   returnNV.InferSourceTypeName.empty()
                                       ? returnNV.TypeAndValue.TypeName
                                       : returnNV.InferSourceTypeName.get(),
                                   returnSourceZeroFilled, &autoType, autoCount);
        if (!frameLocalPointerReturn && !compiler->currentFunctionReturnTV.Pointer
            && !compiler->currentFunctionReturnTV.IsAlias && right != nullptr
            && right->getType()->isStructTy())
            RecordReturnedStructFrameCandidate(compiler, errCtx, returnNV);
    }

// Scopes one loop's deferred element-borrow deletes (LLVMBackend::BeginDeferredLoop). Closed on normal
// exit; on unwinding it only pops, because the re-check can itself throw.
struct DeferredLoopScope
{
        LLVMBackend* compiler;
        size_t mark;
        bool closed = false;
        ~DeferredLoopScope() { if (!closed) compiler->AbandonDeferredLoop(); }
        void Close() { closed = true; compiler->EndDeferredLoop(mark); }
};

// A default argument that names something: evaluated at a call, it looks for later uses of an
// earlier parameter in the body.
static bool DefaultArgumentNamesValue(CFlatParser::FunctionDefinitionContext* function)
{
        auto* types = function->parameterTypeList();
        if (types == nullptr || types->parameterList() == nullptr) return false;
        std::vector<antlr4::tree::ParseTree*> pending;
        for (auto* parameter : types->parameterList()->parameterDeclaration())
            if (parameter->initializer() != nullptr) pending.push_back(parameter->initializer());
        while (!pending.empty())
        {
            auto* node = pending.back();
            pending.pop_back();
            if (RuleAs<CFlatParser::GenericIdentifierContext>(node) != nullptr) return true;
            pending.insert(pending.end(), node->children.begin(), node->children.end());
        }
        return false;
}

/*
 * The code of free function `function` exists. Its body may leave the tree once the walk is past the
 * declaration, unless it is compiled again (a generic's, per instance) or read again: what
 * ReturnsInferredOwned reads is kept apart, taken here where the names of the body resolve.
 */
void MainListener::NoteCompiledBody(CFlatParser::FunctionDefinitionContext* function)
{
        auto* body = function->compoundStatement();
        if (body == nullptr || !parser->IsReleasableBody(body) || DefaultArgumentNamesValue(function)) return;
        // Only these rules hold genericTypeParameters directly; the others (the translation unit's
        // thousands of declarations above all) need no scan.
        const auto mayHoldTypeParameters = [](antlr4::tree::ParseTree* node) {
            auto* rule = TreeAs<antlr4::RuleContext>(node);
            if (rule == nullptr) return false;
            switch (rule->getRuleIndex())
            {
            case CFlatParser::RuleFunctionDefinition: case CFlatParser::RuleStructDefinition:
            case CFlatParser::RuleClassDefinition: case CFlatParser::RulePostfixExpression:
            case CFlatParser::RuleBaseSpecifier: case CFlatParser::RuleGenericIdentifier:
            case CFlatParser::RuleQualifiedGenericIdentifier: case CFlatParser::RuleMemberTypeOwner:
            case CFlatParser::RuleMemberTypeMember:
                return true;
            default:
                return false;
            }
        };
        for (antlr4::tree::ParseTree* node = function; node != nullptr; node = node->parent)
            if (mayHoldTypeParameters(node) && std::ranges::any_of(node->children, [](auto* child) {
                    return RuleAs<CFlatParser::GenericTypeParametersContext>(child) != nullptr; }))
                return;
        FunctionDefinitionIndexScope::NoteReturnOwnership(function, SinkIfConstEvaluator());
        compiledBodies_.push_back(body);
}

void MainListener::ReleaseCompiledBodies()
{
        closureUses_.clear();
        bodyHoldsLambda_.clear();
        for (const auto& pending : pendingInstantiations) compilerLLVM->HoldBodyOf(pending.site);
        for (auto* body : compiledBodies_)
            if (!compilerLLVM->IsBodyHeld(body)) parser->ReleaseBody(body);
        compiledBodies_.clear();
}

void MainListener::WalkFile(antlr4::tree::ParseTree* root)
{
        std::vector<antlr4::tree::ParseTree*> pending{ root };
        CFlatParser::TranslationUnitContext* unit = nullptr;
        while (!pending.empty())
        {
            antlr4::tree::ParseTree* node = pending.back();
            pending.pop_back();
            if (unit != nullptr && node != nullptr && node->parent == unit) ReleaseCompiledBodies();
            if (node == nullptr || !antlr4::RuleContext::is(*node)) continue;
            const size_t rule = static_cast<antlr4::RuleContext*>(node)->getRuleIndex();
            switch (rule)
            {
            case CFlatParser::RuleTranslationUnit:
                unit = static_cast<CFlatParser::TranslationUnitContext*>(node);
                enterTranslationUnit(unit);
                break;
            case CFlatParser::RuleExternalDeclaration:
                enterExternalDeclaration(static_cast<CFlatParser::ExternalDeclarationContext*>(node));
                break;
            case CFlatParser::RuleProgramDefinition:
                enterProgramDefinition(static_cast<CFlatParser::ProgramDefinitionContext*>(node));
                break;
            case CFlatParser::RuleAnnotationArg:
                enterAnnotationArg(static_cast<CFlatParser::AnnotationArgContext*>(node));
                break;
            default:
                break;
            }
            // Under one token only a lone annotation argument needs dispatch: a lone `;` external
            // declaration (a `;`-only file, `if const {;}`) has nothing left to enter.
            if (rule == CFlatParser::RuleAnnotationArgList || !SpansOneToken(node))
                pending.insert(pending.end(), node->children.rbegin(), node->children.rend());
        }
        if (unit != nullptr) exitTranslationUnit(unit);
}

void MainListener::ParseStatement(CFlatParser::StatementContext* statement) {
        auto* compiler = Compiler(statement);
        refusedLogicalProbes_.clear();
        callGivesOwnerUp_.clear();
        // A consume in an enclosing condition lands where this statement starts; its own at its end.
        compiler->FlushIndirectNullSets();
        struct FlushAtEnd
        {
            LLVMBackend* backend;
            ~FlushAtEnd() { backend->FlushIndirectNullSets(); }
        } flushAtEnd{ compiler };
        if (statement->iterationStatement() == nullptr && statement->vectorizeStatement() == nullptr)
        {
            // A loop body: locals it declares are fresh every iteration.
            const bool loopBody = RuleAs<CFlatParser::IterationStatementContext>(statement->parent) != nullptr;
            if (loopBody)
                loopBodyDeclFloors_.emplace_back(statement->parent, compiler->PeekDeclSequence());
            struct PopLoopFloor
            {
                decltype(loopBodyDeclFloors_)* floors;
                ~PopLoopFloor() { if (floors != nullptr) floors->pop_back(); }
            } popFloor{ loopBody ? &loopBodyDeclFloors_ : nullptr };
            ParseStatementBody(statement);
            return;
        }
        // A for-init typedef stays visible through the loop, then ends with the statement.
        LLVMBackend::AliasScopeGuard aliasScope(compiler);
        DeferredLoopScope loop{ compiler, compiler->BeginDeferredLoop() };
        {
            CxxFactRegionScope factLoop(*this, true);
            ParseStatementBody(statement);
            factLoop.Close();
        }
        loop.Close();
}

void MainListener::ParseStatementBody(CFlatParser::StatementContext* statement) {
        RequireStackHeadroom(statement);
        DiagnoseBraceListsUnder(statement);
        auto* compiler = Compiler(statement);
        compiler->SetCurrentDebugLocation(statement->getStart()->getLine());

        auto jump = statement->jumpStatement();
        auto expressStatement = statement->expressionStatement();
        auto iterationStatement = statement->iterationStatement();
        auto vectorizeStatement = statement->vectorizeStatement();
        auto selectionStatement = statement->selectionStatement();

        // `vectorize <loop>` is handled by the iteration path below with the
        // request flag armed. Only counted `for` and `while` can be vectorized;
        // do-while and foreach (which lowers to count()/get() calls) are rejected
        // up front with a clear message rather than a cryptic LLVM remark.
        if (vectorizeStatement != nullptr)
        {
            iterationStatement = vectorizeStatement->iterationStatement();
            if (iterationStatement->Do() ||
                (iterationStatement->declarationSpecifiers() && iterationStatement->In()))
            {
                LogErrorContext(vectorizeStatement,
                    "vectorize supports counted 'for' and 'while' loops only");
                return;
            }
            // Optional FP-math tier flag: 'contract' or 'reassoc' (tiers, not composable;
            // reassoc implies contract). Anything else is rejected.
            vectorizeFpTier_ = VectorizeFpTier::None;
            if (auto* flagId = vectorizeStatement->Identifier())
            {
                const std::string flag = flagId->getText();
                if (flag == "contract")
                    vectorizeFpTier_ = VectorizeFpTier::Contract;
                else if (flag == "reassoc")
                    vectorizeFpTier_ = VectorizeFpTier::Reassoc;
                else
                {
                    LogErrorContext(vectorizeStatement,
                        "vectorize flag must be 'contract' or 'reassoc'");
                    return;
                }
            }
            vectorizeActive_ = true;
            vectorizeLine_ = static_cast<int>(vectorizeStatement->getStart()->getLine());

            // Gather AST facts about this loop so a failed vectorization (detected
            // post-optimization) can report a precise, well-located reason.
            LLVMBackend::VectorizeLoopInfo vinfo;
            vinfo.line = vectorizeLine_;
            vinfo.col  = static_cast<int>(vectorizeStatement->getStart()->getCharPositionInLine());
            vinfo.isWhile = iterationStatement->While() != nullptr && iterationStatement->Do() == nullptr;
            if (vinfo.isWhile)
            {
                auto* cond = iterationStatement->expression();
                if (cond != nullptr)
                {
                    vinfo.condText = cond->getText();
                    vinfo.condLine = static_cast<int>(cond->getStart()->getLine());
                    vinfo.condCol  = static_cast<int>(cond->getStart()->getCharPositionInLine());
                    // A counted loop compares against a bound (< <= > >=); an
                    // equality/sentinel condition (== / !=, e.g. `p != nullptr`)
                    // is the classic non-countable pointer-chase.
                    vinfo.conditionCounted = !ConditionIsSentinel(cond);
                }
            }
            if (auto* call = FindFirstCall(iterationStatement->statement()))
            {
                vinfo.hasCall = true;
                vinfo.callName = call->primaryExpression() ? call->primaryExpression()->getText() : std::string("a function");
                vinfo.callLine = static_cast<int>(call->getStart()->getLine());
                vinfo.callCol  = static_cast<int>(call->getStart()->getCharPositionInLine());
            }
            compiler->AddVectorizeLoopInfo(vinfo);
        }
        auto compoundStatement = statement->compoundStatement();
        auto labeledStatement = statement->labeledStatement();
        auto expectErrorStmt = statement->expectErrorStatement();

        if (labeledStatement != nullptr && !switchStack.empty())
        {
            // Dispatch may reach this label directly. An arm that cannot fall into it hands nothing on.
            if (compiler->CurrentBlockCanFallThrough())
                compiler->MergeMovedStateInto(switchStack.back().preSwitchMoved);
            else
                compiler->RestoreMovedState(switchStack.back().preSwitchMoved);
            // An owning store above this label no longer dominates what follows it (any frame,
            // since a label may sit in a nested block).
            for (auto& frame : compiler->stackNamedVariable)
                compiler->RestoreScopedOwnedRebinds(frame);
            auto fallthroughOwnFlagState = compiler->SaveOwnFlagJoinState();
            auto labelOwnFlagState = compiler->MergeOwnFlagJoinStates(
                fallthroughOwnFlagState, switchStack.back().preSwitchOwnFlag,
                compiler->IsInsideOwnershipControlFrame(LLVMBackend::OwnFlagLoopFrame));
            compiler->RestoreOwnFlagJoinState(labelOwnFlagState);
            // Dispatch may skip earlier case groups: joins made inside the switch move out of its frame.
            compiler->ReanchorOwnFlagJoinsOutOf(LLVMBackend::OwnFlagSwitchFrame);
            RenewCxxFactSwitchCase();
            auto& ctx = switchStack.back();
            llvm::BasicBlock* targetBlock = nullptr;

            if (labeledStatement->Case())
            {
                auto it = ctx.caseMap.find(labeledStatement);
                if (it != ctx.caseMap.end())
                    targetBlock = it->second.block;
            }
            else if (labeledStatement->Default())
            {
                targetBlock = ctx.defaultBlock;
            }

            if (targetBlock)
            {
                compiler->CreateJump(targetBlock);    // fallthrough if no terminator yet
                compiler->SwitchToBlock(targetBlock);
            }

            // Arm-style: inject bound variable, execute body in its own scope, auto-jump to resume.
            // `default =>` and `case _ =>` arms are detected via FatArrow token.
            auto it = ctx.caseMap.find(labeledStatement);
            bool isDefaultArm = labeledStatement->FatArrow() != nullptr
                             && (labeledStatement->Default()
                                 || (labeledStatement->Case()
                                     && labeledStatement->constantExpression()
                                     && labeledStatement->constantExpression()->getText() == "_"));
            bool isArm = (it != ctx.caseMap.end() && it->second.isArmStyle) || isDefaultArm;
            bool hasBound = isArm && it != ctx.caseMap.end() && it->second.isTypeCase && !it->second.boundVarName.empty();

            if (isArm)
            {
                compiler->InitializeBlock(nullptr, true);

                if (hasBound && ctx.condValue)
                {
                    // Extract the data pointer (field 1) from the interface fat ptr and bind it.
                    auto* dataPtr = compiler->builder->CreateExtractValue(ctx.condValue, { 1u }, "typecase_data");
                    llvm::Value* alloca = compiler->AllocaAtEntry(dataPtr->getType(), nullptr, it->second.boundVarName);
                    auto* bindStore = compiler->builder->CreateStore(dataPtr, alloca);
                    // Judged at switch end: an escaping binding retires the owned scrutinee's guard.
                    if (ctx.scrutineeBindSlot != nullptr || ctx.scrutineeNamedSlot != nullptr)
                        ctx.scrutineeArmBinds.push_back({ dataPtr, bindStore });

                    LLVMBackend::NamedVariable nv;
                    nv.Storage  = alloca;
                    nv.Primary  = dataPtr;
                    nv.TypeAndValue.TypeName = it->second.typeCaseName;
                    nv.TypeAndValue.Pointer  = true;
                    nv.IsOwning    = false;
                    compiler->SetStackVariable(it->second.boundVarName, nv);
                    compiler->RecordMoveGenBind(it->second.boundVarName); // fresh type-case arm binding
                }

                ParseStatement(labeledStatement->statement());
                if (compiler->CurrentBlockCanFallThrough())
                    switchStack.back().exitMoved.push_back(compiler->SaveMovedState());
                if (compiler->IsInsertBlockLive() && !compiler->IsCurrentBlockUnreachable())
                    switchStack.back().exitOwnFlag.push_back(compiler->SaveOwnFlagJoinState());
                compiler->CreateBlockBreak(ctx.resumeBlock, true);
                return;
            }

            ParseStatement(labeledStatement->statement());
            return;
        }

        // A label outside a switch names no case (C 6.8.1): its statement, if any, runs in order.
        if (labeledStatement != nullptr && switchStack.empty() && labeledStatement->Identifier() != nullptr)
        {
            if (labeledStatement->statement() != nullptr)
                ParseStatement(labeledStatement->statement());
            return;
        }
        if (jump != nullptr)
        {
            if (jump->Return())
            {
                // Mark the straight-line as returned so the if/else move-merge treats this branch's
                // moves as dead-path even if a (dead) statement follows the return.
                straightLineReturned_ = true;
                if (jump->Default() != nullptr)
                {
                    // return default; - the declared return type's default VALUE, built by the
                    // shared emitter so a struct runs its field initializers (see the `default`
                    // primaryExpression). A void / 'auto' / untyped return has nothing to default
                    // to, so it keeps the flat zero (or no value at all).
                    auto* retTy = compiler->currentFunction->getReturnType();
                    const auto& retTV = compiler->currentFunctionReturnTV;
                    bool abiReturnsValue = compiler->currentFunctionAbiRecipe.hasLowering
                        && compiler->currentFunctionAbiRecipe.retSlot.kind
                            != LLVMBackend::AbiSlot::Direct;
                    bool typedReturn = (!retTy->isVoidTy() || abiReturnsValue)
                        && !compiler->IsAutoReturnCaptureActive()
                        && !retTV.TypeName.empty() && retTV.TypeName != "auto";
                    if (typedReturn)
                        EmitReturnExpression(jump, nullptr, "", true);
                    else
                        compiler->CreateReturnCall(
                            retTy->isVoidTy() ? nullptr : llvm::Constant::getNullValue(retTy));
                }
                else if (auto* blockBody = jump->compoundStatement())
                {
                    compiler->InitializeBlock(nullptr, true);
                    if (auto* blockItems = blockBody->blockItemList())
                        ParseBlockItemList(blockItems);
                    compiler->CreateBlockBreak(nullptr, true);
                }
                else if (auto* brace = jump->returnBraceInitializer())
                    EmitReturnExpression(jump, nullptr, brace->getText(), false, brace);
                else
                {
                    auto express = jump->expression();
                    if (express != nullptr)
                        EmitReturnExpression(jump, express->assignmentExpression(), express->getText());
                    else
                    {
                        // Mirror of the void-ness check in EmitReturnExpression: a value-less
                        // `return;` emits a CreateRetVoid, which the module verifier rejects
                        // (with no source location) in a function that returns a value.
                        // An 'auto' function is emitted against an i64 placeholder and can still
                        // infer void, so its LLVM return type proves nothing here.
                        if (compiler->currentFunction != nullptr
                            && !compiler->IsAutoReturnCaptureActive()
                            && !compiler->currentFunction->getReturnType()->isVoidTy())
                            LogErrorContext(jump, std::format(
                                "cannot 'return' without a value from a function that returns "
                                "'{}' - return a value, or 'return default;' for the type's default value",
                                CurrentReturnTypeSpelling(compiler)));
                        // LAMRET: a probed literal's bare return is a void exit (see EmitReturnExpression).
                        if (compiler->lambdaInferProbeFn != nullptr
                            && compiler->currentFunction == compiler->lambdaInferProbeFn && lambdaReturnProbe_ != nullptr)
                            lambdaReturnProbe_->Sites.push_back({ jump, {}, true });
                        compiler->CreateReturnCall(nullptr);
                    }
                }
                return;
            }
            else if (jump->Continue())
            {
                if (!compiler->HasJumpTargetInCurrentFunction(true))
                {
                    LogErrorContext(jump, "'continue' statement not in loop statement");
                    return;
                }
                NoteCxxFactJump(true);
                // continue re-tests the condition; an always-true condition never exits the loop there.
                compiler->RecordOwnFlagLoopContinueState();
                if (loopConditionAlwaysTrue_.empty() || !loopConditionAlwaysTrue_.back())
                {
                    RecordLoopExitMovedState();
                    compiler->RecordOwnFlagLoopExitState();
                }
                // The jump skips later stores inside the loop: joins made there move out of it.
                compiler->ReanchorOwnFlagJoinsOutOf(LLVMBackend::OwnFlagLoopFrame);
                straightLineJumped_ = true;
                straightLineContinued_ = true;
                compiler->CreateContinueCall();
                return;
            }
            else if (jump->Break())
            {
                if (!compiler->HasJumpTargetInCurrentFunction(false))
                {
                    LogErrorContext(jump, "'break' statement not in loop or switch statement");
                    return;
                }
                NoteCxxFactJump(false);
                // A break whose innermost breakable is the switch joins the switch's exits.
                if (!switchStack.empty() && switchStack.back().loopDepth == loopBreakMovedStates_.size())
                {
                    switchStack.back().exitMoved.push_back(compiler->SaveMovedState());
                    switchStack.back().exitOwnFlag.push_back(compiler->SaveOwnFlagJoinState());
                }
                else
                {
                    RecordLoopExitMovedState();
                    compiler->RecordOwnFlagLoopBreakState();
                    compiler->RecordOwnFlagLoopExitState();
                }
                // The jump skips later stores inside the exited construct: joins made there move out of it.
                compiler->ReanchorOwnFlagJoinsOutOf(LLVMBackend::OwnFlagLoopFrame | LLVMBackend::OwnFlagSwitchFrame);
                straightLineJumped_ = true;
                compiler->CreateBreakCall();
                return;
            }
        }
        else if (expressStatement != nullptr)
        {
            auto express = expressStatement->expression();
            if (express != nullptr)
            {
                // A discarded full expression (`makePlain(2);`). Evaluate via the Named path so we
                // can see whether the result is an unclaimed owning-struct temp and register it for
                // end-of-full-expression destruction (FlushOwnedTemps at the block-item boundary).
                if (auto* assign = express->assignmentExpression())
                {
                    bool bareExpr = !HasAssignmentOperator(assign);
                    auto resultNV = ParseAssignmentExpressionNamed(assign, ResultUse::Discard);
                    if (bareExpr) DiagnoseDiscardedOwningReturn(assign, resultNV);
                    ProcessPlusPlus();
                    RegisterDiscardedOwningStructTemp(resultNV, bareExpr);
                    return;
                }
                ParseExpression(express);
                return;
            }
            // A lone ';' is an empty statement (C 6.8.3): it emits no code.
            return;
        }
        else if (iterationStatement != nullptr)
        {
            // A loop falls through to its resume (it may run zero times or exit normally), so a
            // return in its body does not mark the enclosing straight-line as returned.
            ReturnFlagGuard returnFlagGuard(&straightLineReturned_);
            ReturnFlagGuard jumpFlagGuard(&straightLineJumped_);
            ReturnFlagGuard continueFlagGuard(&straightLineContinued_);
            straightLineContinued_ = false;
            // do-while runs its body once; while/for/for-in may run zero times unless the condition is
            // a literal true (such a loop exits only through break).
            bool loopMayRunZero = false;
            auto isAlwaysTrue = [&](antlr4::tree::ParseTree* condition) {
                auto folded = FoldCompileTimeInt(compiler, condition);
                return folded.has_value() && *folded != 0;
            };
            // A while / for condition that folds false never runs the body: refusals there are not raised.
            const auto loopFold = [&]() -> std::optional<int64_t> {
                if (iterationStatement->Do()) return std::nullopt;
                antlr4::tree::ParseTree* cond = iterationStatement->While()
                    ? static_cast<antlr4::tree::ParseTree*>(iterationStatement->expression())
                    : iterationStatement->forCondition() == nullptr ? nullptr
                    : static_cast<antlr4::tree::ParseTree*>(iterationStatement->forCondition()->assignmentExpression());
                return cond == nullptr ? std::nullopt : FoldGuardCondition(compiler, cond);
            }();
            if (!iterationStatement->Do())
            {
                if (iterationStatement->While())
                    loopMayRunZero = !isAlwaysTrue(iterationStatement->expression());
                else if (iterationStatement->forCondition() != nullptr)
                {
                    auto* cond = iterationStatement->forCondition()->assignmentExpression();
                    loopMayRunZero = cond != nullptr && !isAlwaysTrue(cond);
                }
                else
                    loopMayRunZero = true;  // for-in: the collection may be empty
            }
            const bool conditionAlwaysTrue = iterationStatement->Do()
                ? isAlwaysTrue(iterationStatement->expression())
                : !loopMayRunZero && iterationStatement->In() == nullptr;
            LoopMovedStateGuard loopMovedGuard(this, compiler, loopMayRunZero, conditionAlwaysTrue);
            // Consume the vectorize request immediately so it binds only to this
            // loop level (a nested loop in the body re-reads a cleared flag).
            bool doVectorize = vectorizeActive_;
            int  vectorizeLine = vectorizeLine_;
            VectorizeFpTier fpTier = vectorizeFpTier_;
            vectorizeActive_ = false;
            vectorizeFpTier_ = VectorizeFpTier::None;

            /*
            iterationStatement
                : While '(' expression ')' statement
                | Do statement While '(' expression ')' ';'
                | For '(' forCondition ')' statement
                ;
            forCondition
                : (forDeclaration | expression?) ';' forExpression? ';' forExpression?
                ;
            */

            // Check Do before While: do-while contains the 'while' keyword, so While() returns
            // non-null for both rules. Do() is unambiguous and must be tested first.
            if (iterationStatement->Do())
            {
                OwnershipControlScope loopControlScope(
                    compiler, LLVMBackend::OwnFlagLoopFrame | LLVMBackend::OwnFlagDoWhileFrame);
                auto expression = iterationStatement->expression();
                auto innerStatement = iterationStatement->statement();
                MarkLoopBackEdgeCxxConstPointers(compiler, iterationStatement);
                NoteLoopBodyViewAssignments(compiler, iterationStatement);
                InvalidateLoopViewsBoundToRawCasts(compiler, iterationStatement);

                auto blockInner = compiler->CreateBasicBlock("doWhileInner");
                auto blockCondition = compiler->CreateBasicBlock("doWhileCondition");
                auto blockResume = compiler->CreateBasicBlock("doWhileResume");

                compiler->CreateBlockBreak(blockInner, false);

                compiler->InitializeBlock(blockInner, true, blockCondition, blockResume, blockResume);
                PrepareLoopConditionalDropFlags(innerStatement);
                MarkCxxFactLoopEntersBody(true);
                {
                    LLVMBackend::ConstantDeadArmScope deadArm(compiler, loopFold && *loopFold == 0);
                    ParseControlledBody(innerStatement);
                }
                if ((loopConditionAlwaysTrue_.empty() || !loopConditionAlwaysTrue_.back())
                    && compiler->IsInsertBlockLive() && !compiler->IsCurrentBlockUnreachable())
                    compiler->RecordOwnFlagLoopExitState();
                compiler->CreateContinueCall();

                compiler->InitializeBlock(blockCondition, false);
                auto condition = ParseConditionExpression(expression);
                condition = compiler->CoerceToBoolCondition(condition, true, expression);
                // Free owned-string temps produced inside the condition (e.g. `do {...} while
                // (s.toString() != "x")`) here, in the condition block. The block-item flush runs
                // in the post-loop block, where the dominance guard would drop them and leak.
                compiler->FlushOwnedTemps();
                compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here
                const auto* constantCondition = llvm::dyn_cast<llvm::ConstantInt>(condition);
                if ((constantCondition == nullptr || !constantCondition->isZero())
                    && compiler->IsInsertBlockLive() && !compiler->IsCurrentBlockUnreachable())
                    compiler->CheckOwnFlagLoopBackEdge();
                compiler->CreateConditionJump(condition, blockInner, blockResume);

                // resume
                compiler->InitializeBlock(blockResume, false);

                // pop the stack
                compiler->CreateBlockBreak(nullptr, true);
                return;
            }
            else if (iterationStatement->While())
            {
                OwnershipControlScope loopControlScope(compiler, LLVMBackend::OwnFlagLoopFrame);
                auto expression = iterationStatement->expression();
                auto innerStatement = iterationStatement->statement();
                MarkLoopBackEdgeCxxConstPointers(compiler, iterationStatement);
                NoteLoopBodyViewAssignments(compiler, iterationStatement);
                InvalidateLoopViewsBoundToRawCasts(compiler, iterationStatement);

                auto blockCondition = compiler->CreateBasicBlock("whileCondition");
                auto blockInner = compiler->CreateBasicBlock("whileInner");
                auto blockResume = compiler->CreateBasicBlock("whileResume");

                compiler->CreateBlockBreak(blockCondition, false);

                compiler->InitializeBlock(blockCondition, true, blockCondition, blockResume, blockResume);
                auto condition = ParseConditionExpression(expression);
                condition = compiler->CoerceToBoolCondition(condition, true, expression);
                // Free owned-string temps from the condition in the condition block (see do-while).
                // Runs each iteration after the guard is evaluated.
                compiler->FlushOwnedTemps();
                compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here

                // A constant-true guard (`while (true)` / `while (1)`) can only be
                // left via `break`. Branch unconditionally into the body so the
                // resume block keeps a predecessor only when a break targets it.
                // CreateConditionJump would instead emit a cond-br that always
                // lists blockResume as a successor, making the dead exit look like
                // a live fall-through path and wrongly demanding a trailing return.
                // When no break targets it, blockResume is left predecessor-less;
                // IsCurrentBlockUnreachable() then recognizes it as dead at the end
                // of the enclosing function/lambda (see the missing-return checks).
                if (compiler->IsConstantTruthy(condition))
                {
                    compiler->CreateBlockBreak(blockInner, false);  // unconditional br to body
                    MarkCxxFactLoopEntersBody(false);
                }
                else
                    compiler->CreateConditionJump(condition, blockInner, blockResume);

                compiler->InitializeBlock(blockInner, false);
                {
                    int prevBody = currentVectorizeBodyLine_;
                    if (doVectorize) currentVectorizeBodyLine_ = vectorizeLine;
                    // Apply the FP-math tier to the body's FP ops; save/restore so nothing
                    // outside the lexical body inherits the flags (and outer scopes compose).
                    llvm::FastMathFlags prevFMF = compiler->builder->getFastMathFlags();
                    ApplyVectorizeFpTier(compiler, fpTier);
                    PrepareLoopConditionalDropFlags(innerStatement);
                    {
                        LLVMBackend::ConstantDeadArmScope deadArm(compiler, loopFold && *loopFold == 0);
                        ParseControlledBody(innerStatement);
                    }
                    compiler->builder->setFastMathFlags(prevFMF);
                    currentVectorizeBodyLine_ = prevBody;
                }
                compiler->CreateContinueCall();

                // The back-edge to blockCondition is now the terminator of the
                // current block (the loop latch); stamp the vectorize hint on it.
                if (doVectorize)
                    compiler->AttachVectorizeHintToCurrentLatch(vectorizeLine);

                // resume
                compiler->InitializeBlock(blockResume, false);

                // pop the stack
                compiler->CreateBlockBreak(nullptr, true);

                return;
            }
            else if (iterationStatement->For())
            {
                // Classic for-loop: for (init; cond; inc) statement
                if (iterationStatement->forCondition())
                {
                    auto forCondition = iterationStatement->forCondition();
                    auto declaration = forCondition->forDeclaration();
                    auto expressionStatementCtx = forCondition->expressionStatement();
                    auto expressionCtx = expressionStatementCtx != nullptr
                        ? expressionStatementCtx->expression() : nullptr;
                    auto forIncrementCtx = forCondition->forExpression();
                    auto compareCtx = forCondition->assignmentExpression();
                    auto innerStatement = iterationStatement->statement();

                    auto blockInit = compiler->CreateBasicBlock("forInit");
                    auto blockCondition = compiler->CreateBasicBlock("forCondition");
                    auto blockInner = compiler->CreateBasicBlock("forInner");
                    auto blockIncrement = compiler->CreateBasicBlock("forIncrement");
                    auto blockResume = compiler->CreateBasicBlock("forResume");
                    // Normal exit only: frees the for-init scope, then joins blockResume. A break
                    // frees the scope on its own edge and jumps to blockResume directly.
                    auto blockExit = compiler->CreateBasicBlock("forExit");

                    compiler->CreateBlockBreak(blockInit, false);

                    // Init => Condition => Inner => Increment => Condition

                    // initialization
                    compiler->InitializeBlock(blockInit, true, blockIncrement, blockResume, blockResume);
                    if (declaration)
                    {
                        // The init's owned temps die at the end of its full-expression, once (C++
                        // [stmt.for]). Flush only what the declaration registered: the condition block
                        // runs every iteration, and body temps must keep their master ledger.
                        auto initTempMark = compiler->MarkOwnedTemps();
                        ParseForDeclaration(declaration);
                        compiler->FlushOwnedTempsSince(initTempMark, nullptr);
                    }
                    if (expressionCtx)
                    {
                        // Evaluate the initializer with the same discarded-expression semantics as a statement.
                        auto* initAssign = expressionCtx->assignmentExpression();
                        bool bareExpr = !HasAssignmentOperator(initAssign);
                        auto nv = ParseAssignmentExpressionNamed(initAssign, ResultUse::Discard);
                        if (bareExpr) DiagnoseDiscardedOwningReturn(initAssign, nv);
                        ProcessPlusPlus();
                        RegisterDiscardedOwningStructTemp(nv, bareExpr);
                        compiler->FlushOwnedTemps();
                        compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here
                    }

                    OwnershipControlScope loopControlScope(
                        compiler, LLVMBackend::OwnFlagLoopFrame | LLVMBackend::OwnFlagLoopIncrementFrame);
                    MarkLoopBackEdgeCxxConstPointers(compiler, iterationStatement);
                    NoteLoopBodyViewAssignments(compiler, iterationStatement);
                    InvalidateLoopViewsBoundToRawCasts(compiler, iterationStatement);

                    compiler->CreateBlockBreak(blockCondition, false);

                    // Condition
                    compiler->InitializeBlock(blockCondition, false);
                    llvm::Value* condition = nullptr;
                    if (compareCtx == nullptr)
                        condition = llvm::ConstantInt::getTrue(*compiler->context);
                    else
                    {
                        auto* compareCond = compareCtx->conditionalExpression();
                        condition = compareCond != nullptr
                            ? ConvertConditionToBool(ParseConditionalExpression(compareCond))
                            : ParseAssignmentExpression(compareCtx);
                        condition = compiler->CoerceToBoolCondition(condition, true, compareCtx);
                    }
                    // Free owned-string temps from the condition in the condition block (see do-while).
                    compiler->FlushOwnedTemps();
                    compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here
                    const bool omittedCondition = compareCtx == nullptr;
                    if (omittedCondition)
                    {
                        compiler->CreateBlockBreak(blockInner, false);
                        MarkCxxFactLoopEntersBody(false);
                    }
                    else
                        compiler->CreateConditionJump(condition, blockInner, blockExit);

                    // Inner statement
                    compiler->InitializeBlock(blockInner, false);
                    {
                        int prevBody = currentVectorizeBodyLine_;
                        if (doVectorize) currentVectorizeBodyLine_ = vectorizeLine;
                        // Apply the FP-math tier to every FP op the body emits (see while-form).
                        llvm::FastMathFlags prevFMF = compiler->builder->getFastMathFlags();
                        ApplyVectorizeFpTier(compiler, fpTier);
                        PrepareLoopConditionalDropFlags(innerStatement);
                        {
                            LLVMBackend::ConstantDeadArmScope deadArm(compiler, loopFold && *loopFold == 0);
                            ParseControlledBody(innerStatement);
                        }
                        compiler->builder->setFastMathFlags(prevFMF);
                        currentVectorizeBodyLine_ = prevBody;
                    }
                    compiler->CreateContinueCall();

                    // Increment
                    compiler->InitializeBlock(blockIncrement, false);

                    if (forIncrementCtx != nullptr)
                    {
                        auto assignments = forIncrementCtx->assignmentExpression();
                        for (auto assign : assignments)
                        {
                            // A for-update is a discard position too (its value is unused).
                            bool bareExpr = !HasAssignmentOperator(assign);
                            auto nv = ParseAssignmentExpressionNamed(assign, ResultUse::Discard);
                            if (bareExpr) DiagnoseDiscardedOwningReturn(assign, nv);
                            ProcessPlusPlus();
                            RegisterDiscardedOwningStructTemp(nv, bareExpr);
                        }
                    }
                    // Flush HERE, not in the condition block: the increment block does not
                    // dominate the condition, so a temp registered here would never be freed.
                    compiler->FlushOwnedTemps();
                    compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here
                    compiler->CheckOwnFlagLoopBackEdge();

                    compiler->CreateBlockBreak(blockCondition, false);

                    // The increment block's back-edge to blockCondition is the
                    // loop latch terminator; stamp the vectorize hint on it.
                    if (doVectorize)
                        compiler->AttachVectorizeHintToCurrentLatch(vectorizeLine);

                    // Normal exit: free and pop the for-init scope once, then join resume.
                    compiler->InitializeBlock(blockExit, false);
                    if (omittedCondition)
                    {
                        // No edge enters this block; only the for-init scope still has to be popped.
                        compiler->CreateBlockBreak(nullptr, true);
                        compiler->builder->CreateUnreachable();
                    }
                    else
                        compiler->CreateBlockBreak(blockResume, true);

                    // resume (break target: the break already freed the scope)
                    compiler->InitializeBlock(blockResume, false);

                    return;
                }
                // Range-based for: for (T x in collection) statement
                else if (iterationStatement->declarationSpecifiers() && iterationStatement->In())
                {
                    OwnershipControlScope loopControlScope(compiler, LLVMBackend::OwnFlagLoopFrame);
                    auto declSpecCtx = iterationStatement->declarationSpecifiers();
                    auto varNameTok  = iterationStatement->Identifier();
                    auto collExprCtx = iterationStatement->expression();
                    auto bodyStmt    = iterationStatement->statement();
                    MarkLoopBackEdgeCxxConstPointers(compiler, iterationStatement);
                    NoteLoopBodyViewAssignments(compiler, iterationStatement);
                    InvalidateLoopViewsBoundToRawCasts(compiler, iterationStatement);

                    std::string varName = varNameTok->getText();

                    auto blockInit      = compiler->CreateBasicBlock("forRangeInit");
                    auto blockCond      = compiler->CreateBasicBlock("forRangeCond");
                    auto blockInner     = compiler->CreateBasicBlock("forRangeInner");
                    auto blockIncrement = compiler->CreateBasicBlock("forRangeIncrement");
                    auto blockResume    = compiler->CreateBasicBlock("forRangeResume");

                    compiler->CreateBlockBreak(blockInit, false);

                    // Push scope; continue -> increment, break/else -> resume
                    compiler->InitializeBlock(blockInit, true, blockIncrement, blockResume, blockResume);

                    // Evaluate the collection expression (needs typed NamedVariable for dispatch).
                    // These are ambient call-result markers; do not let a nested call make a
                    // later range-for operand look like the outermost temporary.
                    compiler->lastCxxRetTemp_ = nullptr;
                    compiler->lastCxxRetValue_ = nullptr;
                    // The header's temporaries live until the loop is left, like a local declared before it.
                    const auto headerTempMark = compiler->MarkOwnedTemps();
                    const size_t headerFrame = compiler->stackNamedVariable.size() - 1;
                    auto holdHeaderTemps = [&] {
                        ProcessPlusPlus();
                        compiler->FlushIndirectNullSets();
                        compiler->HoldOwnedTempsSince(headerTempMark, headerFrame);
                    };
                    auto collNV = ParseAssignmentExpressionNamed(collExprCtx->assignmentExpression());
                    auto* collectionRetTemp = compiler->lastCxxRetTemp_;
                    auto* collectionRetValue = compiler->lastCxxRetValue_;
                    // An owned `new` / `move` result that IS the collection is a header temporary too, unless
                    // the header already stored it (`(p = mk())`: that variable owns it).
                    if (collNV.Primary != nullptr
                        && std::none_of(collNV.Primary->user_begin(), collNV.Primary->user_end(), [&](llvm::User* user) {
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                            return store != nullptr && store->getValueOperand() == collNV.Primary;
                        }))
                        compiler->RegisterOwnedPtrTemp(collNV.Primary);

                    // Spill into alloca if the collection was returned by value (no storage)
                    bool collectionBound = false;
                    if (collNV.Storage == nullptr && collNV.Primary != nullptr)
                    {
                        llvm::Type* ty = collNV.BaseType;
                        if (!ty) ty = compiler->GetType(collNV.TypeAndValue);
                        /*
                         * An owning by-value result (`for (x in mk())`, `.copy()`, `keys()`) is the
                         * object __range names ([stmt.ranged]): bind it as a hidden loop-scope local so
                         * the loop scope destroys it once on every exit (end, break, return).
                         */
                        const auto& collTv = collNV.TypeAndValue;
                        const bool ownsCollectionTemp = compiler->IsProducedTempValue(collNV.Primary)
                            && !collTv.Pointer && !collTv.IsAlias && !collTv.IsArrayView
                            && !collTv.IsInterface && !collNV.IsAliasBorrow && !collNV.FromOwningTempField
                            && !collTv.TypeName.empty() && collTv.TypeName != "string"
                            && !compiler->IsCxxRecord(collTv.TypeName)
                            && compiler->IsOwningValueType(collTv.TypeName);
                        llvm::Value* spill = nullptr;
                        // A classified struct is destroyed in its own sret slot (no bitwise relocation).
                        if (ownsCollectionTemp && compiler->IsLoweredCFlatOnlyStruct(collTv.TypeName))
                        {
                            llvm::Value* slot = nullptr;
                            if (collNV.Primary == compiler->lastLoweredRetValue_)
                                slot = compiler->lastLoweredRetTemp_;
                            else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(collNV.Primary))
                                slot = load->getPointerOperand();
                            if (llvm::isa_and_nonnull<llvm::AllocaInst>(slot))
                                spill = slot;
                        }
                        if (spill == nullptr)
                        {
                            spill = compiler->CreateAlloca(ty);
                            compiler->CreateAssignment(collNV.Primary, spill);
                        }
                        collNV.Storage = spill;
                        collNV.Primary = nullptr;
                        if (ownsCollectionTemp)
                        {
                            auto collectionType = collTv;
                            collectionType.VariableName = "__cflat_range_collection";
                            auto& collectionVariable =
                                compiler->GetOrCreateStackVariable(collectionType.VariableName);
                            collectionVariable.Storage = spill;
                            collectionVariable.Primary = nullptr;
                            collectionVariable.BaseType = ty;
                            collectionVariable.TypeAndValue = collectionType;
                            compiler->RecordMoveGenBind(collectionType.VariableName);
                            collectionBound = true;
                        }
                    }

                    // Parsed once for every leg below (WinRT, fixed array, interface, container)
                    // so the by-value ownership guard that follows covers all of them.
                    auto elemType = ParseDeclarationSpecifiers(declSpecCtx);
                    elemType.VariableName = varName;

                    // A CFlat range has no iterator operator* result to deduce from. Reuse the
                    // resolved slot type for the native indexed shapes that expose one directly.
                    if (elemType.TypeName == "auto")
                    {
                        LLVMBackend::TypeAndValue inferredElement;
                        bool haveInferredElement = false;
                        const bool fixedArray = collNV.BaseType
                            && llvm::isa<llvm::ArrayType>(collNV.BaseType);
                        if ((fixedArray || collNV.TypeAndValue.IsArrayView)
                            && collNV.TypeAndValue.Rare.get().ConstInnerDimensions.empty())
                        {
                            inferredElement = collNV.TypeAndValue;
                            const int elementDepth = collNV.TypeAndValue.ElementPointerDepth();
                            inferredElement.Pointer = elementDepth > 0;
                            inferredElement.ElemPointer = elementDepth >= 2;
                            inferredElement.PointerDepth = elementDepth >= 3 ? elementDepth : 0;
                            inferredElement.IsArrayView = false;
                            inferredElement.ConstArraySize = 0;
                            if (inferredElement.Rare.engaged()) inferredElement.Rare.mut().ConstInnerDimensions.clear();
                            haveInferredElement = true;
                        }
                        else
                        {
                            const std::string_view containerBase = MangledBase(collNV.TypeAndValue.TypeName);
                            if (containerBase == "list" || containerBase == "array")
                            {
                                const auto data = compiler->GetDataStructure(collNV.TypeAndValue.TypeName);
                                const std::string dataFieldName = containerBase == "list" ? "_data" : "_ptr";
                                for (const auto& field : data.StructFields)
                                {
                                    if (field.VariableName != dataFieldName || !field.Pointer) continue;
                                    inferredElement = field;
                                    int elementDepth = inferredElement.ValuePointerDepth();
                                    if (elementDepth == 0) break;
                                    --elementDepth;
                                    inferredElement.Pointer = elementDepth > 0;
                                    inferredElement.ElemPointer = elementDepth >= 2;
                                    inferredElement.PointerDepth = elementDepth >= 3 ? elementDepth : 0;
                                    haveInferredElement = true;
                                    break;
                                }
                            }
                        }
                        if (haveInferredElement)
                        {
                            const bool borrow = elemType.IsAlias;
                            static_cast<LLVMBackend::TypeAndValue&>(elemType) = inferredElement;
                            elemType.IsAlias = borrow;
                            elemType.VariableName = varName;
                        }
                    }

                    const std::string shownElemType = SpellType(*compiler, elemType);

                    // Imported winmd interface receiver -> iterate through the WinRT IIterable<T> /
                    // IIterator<T> COM protocol instead of the count()/get() index path below.
                    if (compiler->IsWinrtThinInterface(collNV.TypeAndValue.TypeName))
                    {
                        std::string collTypeName = collNV.TypeAndValue.TypeName;

                        std::string elemArg = elemType.TypeName;

                        // Synthesize IIterable<T> and IIterator<T> (COM vtable + thin ptr + PIID).
                        std::string iterableName = MangledGenericName(LLVMBackend::kWinrtIIterable, { elemArg });
                        std::string iteratorName = MangledGenericName(LLVMBackend::kWinrtIIterator, { elemArg });
                        bool haveIterable = compiler->InstantiateWinrtGenericInterface(LLVMBackend::kWinrtIIterable, { elemArg }, iterableName);
                        bool haveIterator = compiler->InstantiateWinrtGenericInterface(LLVMBackend::kWinrtIIterator, { elemArg }, iteratorName);
                        auto* iidGlobal = haveIterable ? compiler->EmitIidGlobalFor(iterableName) : nullptr;
                        if (!haveIterable || !haveIterator || !iidGlobal)
                        {
                            LogErrorContext(iterationStatement,
                                "foreach over a WinRT interface needs IIterable<T>/IIterator<T> "
                                "(import \"Windows.Foundation.winmd\") and a scalar/named element type");
                            return;
                        }

                        auto* i8PtrTy = cflat_llvm::PointerTo(compiler->builder->getInt8Ty());
                        auto* i8Ty    = compiler->builder->getInt8Ty();
                        auto* nullPtr = llvm::ConstantPointerNull::get(i8PtrTy);

                        // The live interface pointer (load it out of storage if it is a variable).
                        llvm::Value* objVal = collNV.Primary;
                        if (!objVal) objVal = compiler->builder->CreateLoad(i8PtrTy, collNV.Storage);

                        auto iterableAlloca = compiler->CreateAlloca(i8PtrTy);
                        auto iteratorAlloca = compiler->CreateAlloca(i8PtrTy);
                        auto hasAlloca      = compiler->CreateAlloca(i8Ty);
                        compiler->builder->CreateStore(nullPtr, iterableAlloca);
                        compiler->builder->CreateStore(nullPtr, iteratorAlloca);

                        auto elemAlloca = compiler->CreateLocalVariable(elemType);
                        holdHeaderTemps();
                        compiler->InitializeBlock(nullptr, true, blockIncrement, blockResume, blockResume);

                        // QueryInterface the receiver for IIterable<T> (IVector<T> only *requires*
                        // it; an object that already is IIterable answers with itself + AddRef).
                        auto* iidPtr = compiler->builder->CreateBitCast(iidGlobal, i8PtrTy);
                        auto* ppvIterable = compiler->builder->CreateBitCast(iterableAlloca, i8PtrTy);
                        auto* hrQI = compiler->EmitWinrtThinSlotCall(objVal, collTypeName, "QueryInterface", { iidPtr, ppvIterable });
                        auto* iterableV = compiler->builder->CreateLoad(i8PtrTy, iterableAlloca);
                        auto* qiOk = compiler->builder->CreateAnd(
                            compiler->builder->CreateICmpEQ(hrQI, compiler->builder->getInt32(0)),
                            compiler->builder->CreateICmpNE(iterableV, nullPtr));

                        auto blockFirst = compiler->CreateBasicBlock("forIterFirst");
                        compiler->CreateConditionJump(qiOk, blockFirst, blockResume);

                        // First(&iterator) -> the IIterator<T>; bail to cleanup if it fails.
                        compiler->InitializeBlock(blockFirst, false);
                        auto* ppvIter = compiler->builder->CreateBitCast(iteratorAlloca, i8PtrTy);
                        auto* hrFirst = compiler->EmitWinrtThinSlotCall(iterableV, iterableName, "First", { ppvIter });
                        auto* iterV0 = compiler->builder->CreateLoad(i8PtrTy, iteratorAlloca);
                        auto* firstOk = compiler->builder->CreateAnd(
                            compiler->builder->CreateICmpEQ(hrFirst, compiler->builder->getInt32(0)),
                            compiler->builder->CreateICmpNE(iterV0, nullPtr));
                        compiler->CreateConditionJump(firstOk, blockCond, blockResume);

                        // Condition: get_HasCurrent.
                        compiler->InitializeBlock(blockCond, false);
                        auto* iterC = compiler->builder->CreateLoad(i8PtrTy, iteratorAlloca);
                        auto* ppHas = compiler->builder->CreateBitCast(hasAlloca, i8PtrTy);
                        compiler->EmitWinrtThinSlotCall(iterC, iteratorName, "get_HasCurrent", { ppHas });
                        auto* hasV = compiler->builder->CreateICmpNE(
                            compiler->builder->CreateLoad(i8Ty, hasAlloca), compiler->builder->getInt8(0));
                        compiler->CreateConditionJump(hasV, blockInner, blockResume);

                        // Body: bind the element via get_Current, run the loop body.
                        compiler->InitializeBlock(blockInner, false);
                        auto* iterI = compiler->builder->CreateLoad(i8PtrTy, iteratorAlloca);
                        auto* elemOut = compiler->builder->CreateBitCast(elemAlloca, i8PtrTy);
                        compiler->EmitWinrtThinSlotCall(iterI, iteratorName, "get_Current", { elemOut });
                        compiler->RecordMoveGenBind(varName); // element is a fresh binding each iteration
                        PrepareLoopConditionalDropFlags(bodyStmt);
                        ParseControlledBody(bodyStmt);
                        compiler->CreateContinueCall();

                        // Increment slot (continue target): MoveNext, then re-test HasCurrent.
                        compiler->InitializeBlock(blockIncrement, false);
                        auto* iterM = compiler->builder->CreateLoad(i8PtrTy, iteratorAlloca);
                        auto* ppHas2 = compiler->builder->CreateBitCast(hasAlloca, i8PtrTy);
                        compiler->EmitWinrtThinSlotCall(iterM, iteratorName, "MoveNext", { ppHas2 });
                        compiler->CreateBlockBreak(blockCond, false);

                        // Resume: null-safe Release of the iterator and the QI'd iterable.
                        compiler->InitializeBlock(blockResume, false);
                        compiler->CreateBlockBreak(nullptr, true);
                        auto releaseIfNonNull = [&](llvm::AllocaInst* slotAlloca, const std::string& thinNm) {
                            auto* p = compiler->builder->CreateLoad(i8PtrTy, slotAlloca);
                            auto* nn = compiler->builder->CreateICmpNE(p, nullPtr);
                            auto relBB  = compiler->CreateBasicBlock("forIterRel");
                            auto contBB = compiler->CreateBasicBlock("forIterRelCont");
                            compiler->CreateConditionJump(nn, relBB, contBB);
                            compiler->InitializeBlock(relBB, false);
                            compiler->EmitWinrtThinSlotCall(p, thinNm, "Release", {});
                            compiler->CreateBlockBreak(contBB, false);
                            compiler->InitializeBlock(contBB, false);
                        };
                        releaseIfNonNull(iteratorAlloca, iteratorName);
                        releaseIfNonNull(iterableAlloca, iterableName);
                        compiler->CreateBlockBreak(nullptr, true);
                        return;
                    }

                    bool isFaceType   = compiler->IsInterfaceType(collNV.TypeAndValue.TypeName);
                    bool isFixedArray = collNV.BaseType && llvm::isa<llvm::ArrayType>(collNV.BaseType);
                    bool isArrayView  = collNV.TypeAndValue.IsArrayView;
                    bool isDirectContainer = MangledBase(collNV.TypeAndValue.TypeName) == "list"
                        || MangledBase(collNV.TypeAndValue.TypeName) == "array";

                    // Imported C++ containers use the C++ range protocol directly. In
                    // particular, do not route them through CFlat's count()/get() protocol:
                    // begin/end also covers containers whose only indexing shape is an iterator.
                    /*
                     * [stmt.ranged]: a class with members named begin AND end iterates through
                     * __range.begin() / __range.end(); any other class through begin(__range) /
                     * end(__range) found by argument-dependent lookup only (directory_iterator).
                     */
                    const std::string collTypeName = collNV.TypeAndValue.TypeName;
                    const bool cxxRangeCandidate = !isFaceType && !isFixedArray && !isArrayView
                        && compiler->IsCxxRecord(collTypeName);
                    // Complete lookup selects the member form (clang), so a non-callable pair is
                    // refused below. A count() class keeps its CFlat count-protocol route.
                    const bool cxxNamedPair = cxxRangeCandidate
                        && compiler->CxxClassHasScopeName(collTypeName, "begin")
                        && compiler->CxxClassHasScopeName(collTypeName, "end");
                    const bool cxxCallablePair = cxxRangeCandidate
                        && compiler->CxxClassHasMemberNamed(collTypeName, "begin")
                        && compiler->CxxClassHasMemberNamed(collTypeName, "end");
                    const bool cxxMemberRange = cxxCallablePair
                        || (cxxNamedPair && !compiler->CxxClassHasMemberNamed(collTypeName, "count"));
                    if (cxxRangeCandidate)
                    {
                        compiler->EnsureCxxMemberProjected(collTypeName, "begin");
                        compiler->EnsureCxxMemberProjected(collTypeName, "end");
                    }
                    // A STATIC begin/end (empty_view's) is still `__range.begin()` in C++.
                    auto isStaticOnly = [&](const char* name) {
                        return cxxRangeCandidate
                            && compiler->IsCxxStaticMethod(collTypeName, name, /*staticOnly*/ true);
                    };
                    auto hasMethod = [&](const char* name) {
                        const auto* info = compiler->GetCxxClassInfo(collTypeName);
                        return info != nullptr
                            && (std::find(info->instanceMethodNames.begin(),
                                          info->instanceMethodNames.end(), name)
                                    != info->instanceMethodNames.end()
                                || (std::string_view(name) != "count" && isStaticOnly(name)));
                    };
                    // A member whose return type is not registered yet (a view's nested
                    // iterator) is requested the way a written `r.begin()` call requests it.
                    if (cxxMemberRange)
                        for (const char* name : { "begin", "end" })
                            if (!hasMethod(name))
                                compiler->TryBindRefusedCxxMember(collTypeName, name);
                    const auto* foreignInfo = compiler->GetCxxClassInfo(collTypeName);
                    const bool hasBegin = hasMethod("begin");
                    const bool hasEnd = hasMethod("end");
                    const bool hasCountGetProtocol =
                        compiler->CxxClassHasMemberNamed(collTypeName, "count")
                        && compiler->CxxClassHasMemberNamed(collTypeName, "get");
                    std::string freeBeginName;
                    std::string freeEndName;
                    std::string freeError;
                    const std::string cflatBase =
                        collTypeName.substr(0, collTypeName.find('$'));
                    const size_t cflatDot = cflatBase.rfind('.');
                    const std::string adlScope = cflatDot == std::string::npos
                        ? std::string("__cxx_free") : cflatBase.substr(0, cflatDot);
                    std::set<std::string> associatedNamespaces;
                    bool hasAssociatedHiddenFriend = false;
                    bool associatedSetNeedsClang = false;
                    std::set<std::string> visitedAssociatedTypes;
                    std::function<void(const std::string&)> collectAssociatedTypes =
                        [&](const std::string& typeName) {
                            if (!visitedAssociatedTypes.insert(typeName).second) return;
                            const std::string mappedBase = typeName.substr(0, typeName.find('$'));
                            const size_t mappedDot = mappedBase.rfind('.');
                            const std::string typeNamespace = mappedDot == std::string::npos
                                ? "__cxx_free" : mappedBase.substr(0, mappedDot);
                            // Standard-library range access templates may be visible to Clang but
                            // absent from the extracted signature index.
                            if (typeNamespace == "std" || typeNamespace.starts_with("std."))
                                associatedSetNeedsClang = true;
                            std::string mappedScope = typeNamespace;
                            while (!mappedScope.empty())
                            {
                                associatedNamespaces.insert(mappedScope);
                                const size_t parentDot = mappedScope.rfind('.');
                                if (parentDot == std::string::npos) break;
                                mappedScope.resize(parentDot);
                            }
                            std::string canonical = compiler->CxxRecordCanonicalSpelling(typeName);
                            if (canonical.empty())
                            {
                                associatedSetNeedsClang = true;
                                return;
                            }
                            for (std::string_view prefix : { "class ", "struct ", "union " })
                                if (canonical.starts_with(prefix))
                                {
                                    canonical.erase(0, prefix.size());
                                    break;
                                }
                            const size_t templateArgs = canonical.find('<');
                            if (templateArgs != std::string::npos)
                                associatedSetNeedsClang = true;
                            const std::string recordName = canonical.substr(0, templateArgs);
                            const size_t scopeEnd = recordName.rfind("::");
                            const std::string canonicalNamespace = scopeEnd == std::string::npos
                                ? "__cxx_free" : recordName.substr(0, scopeEnd);
                            std::string canonicalMapped = canonicalNamespace;
                            for (size_t separator = canonicalMapped.find("::");
                                 separator != std::string::npos;
                                 separator = canonicalMapped.find("::", separator + 1))
                                canonicalMapped.replace(separator, 2, ".");
                            if (canonicalMapped != typeNamespace)
                                associatedSetNeedsClang = true;
                            std::string scope = scopeEnd == std::string::npos
                                ? "__cxx_free" : recordName.substr(0, scopeEnd);
                            for (size_t separator = scope.find("::"); separator != std::string::npos;
                                 separator = scope.find("::", separator + 1))
                                scope.replace(separator, 2, ".");
                            while (!scope.empty())
                            {
                                associatedNamespaces.insert(scope);
                                const size_t parentSeparator = scope.rfind('.');
                                if (parentSeparator == std::string::npos) break;
                                scope.resize(parentSeparator);
                            }
                            const auto hasRangeFriend = [](const auto& entry) {
                                return std::find(entry.friendNames.begin(), entry.friendNames.end(), "begin")
                                        != entry.friendNames.end()
                                    || std::find(entry.friendNames.begin(), entry.friendNames.end(), "end")
                                        != entry.friendNames.end();
                            };
                            if (auto record = compiler->cxxRecordEntries_.find(typeName);
                                record != compiler->cxxRecordEntries_.end())
                                hasAssociatedHiddenFriend = hasAssociatedHiddenFriend
                                    || hasRangeFriend(record->second);

                            // A nested class also associates every enclosing class for ADL.
                            // Split only namespace separators outside template arguments.
                            std::vector<size_t> enclosingSeparators;
                            int templateDepth = 0;
                            for (size_t i = 0; i + 1 < recordName.size(); ++i)
                            {
                                if (recordName[i] == '<') ++templateDepth;
                                else if (recordName[i] == '>') --templateDepth;
                                else if (templateDepth == 0 && recordName[i] == ':'
                                         && recordName[i + 1] == ':')
                                {
                                    enclosingSeparators.push_back(i);
                                    ++i;
                                }
                            }
                            for (size_t i = 0; i < enclosingSeparators.size(); ++i)
                            {
                                const std::string enclosing = recordName.substr(0, enclosingSeparators[i]);
                                bool foundRecord = false;
                                for (const auto& [_, entry] : compiler->cxxRecordEntries_)
                                {
                                    std::string entryName = entry.canonicalCtype;
                                    for (std::string_view prefix : { "class ", "struct ", "union " })
                                        if (entryName.starts_with(prefix))
                                        {
                                            entryName.erase(0, prefix.size());
                                            break;
                                        }
                                    if (entryName == enclosing)
                                    {
                                        foundRecord = true;
                                        hasAssociatedHiddenFriend = hasAssociatedHiddenFriend
                                            || hasRangeFriend(entry);
                                        break;
                                    }
                                }
                                if (!foundRecord)
                                {
                                    std::string mappedNamespace = enclosing;
                                    for (size_t separator = mappedNamespace.find("::");
                                         separator != std::string::npos;
                                         separator = mappedNamespace.find("::", separator + 1))
                                        mappedNamespace.replace(separator, 2, ".");
                                    if (!compiler->namespaceTable.count(mappedNamespace))
                                        associatedSetNeedsClang = true;
                                }
                            }
                            if (const auto* info = compiler->GetCxxClassInfo(typeName))
                                for (const auto& base : info->bases)
                                    collectAssociatedTypes(base.name);
                        };
                    collectAssociatedTypes(collTypeName);
                    const bool hasAssociatedFreeRangeCandidate = associatedSetNeedsClang
                        || hasAssociatedHiddenFriend
                        || std::any_of(associatedNamespaces.begin(), associatedNamespaces.end(),
                            [&](const std::string& scope) {
                                const std::string beginName = scope == "__cxx_free"
                                    ? "begin" : scope + ".begin";
                                const std::string endName = scope == "__cxx_free"
                                    ? "end" : scope + ".end";
                                return compiler->cxxFunctionSignatures_.count(beginName) != 0
                                    || compiler->cxxFunctionSignatures_.count(endName) != 0
                                    || compiler->HasCxxFunctionTemplate(beginName)
                                    || compiler->HasCxxFunctionTemplate(endName);
                            });
                    const bool needsAssociatedFreeRangeLookup = cxxRangeCandidate
                        && !cxxMemberRange && !collNV.TypeAndValue.Pointer;
                    const bool shouldProbeAssociatedFreeRange = needsAssociatedFreeRangeLookup
                        && (!hasCountGetProtocol || hasAssociatedFreeRangeCandidate);
                    if (compiler->verbose && needsAssociatedFreeRangeLookup)
                    {
                        std::cout << std::format(
                            "[verbose] C++ range-for ADL probe {}: candidate={}, count/get={}\n",
                            collTypeName, hasAssociatedFreeRangeCandidate, hasCountGetProtocol);
                    }
                    if (shouldProbeAssociatedFreeRange)
                    {
                        auto requestFree = [&](const char* name) {
                            // __range is a named reference: begin/end see an LVALUE even for a
                            // temporary collection. Only the type and value category matter here.
                            LLVMBackend::NamedVariable rangeArg = collNV;
                            rangeArg.TypeAndValue.VariableName.clear();
                            rangeArg.Primary = nullptr;
                            rangeArg.Storage = nullptr;
                            rangeArg.TypeAndValue.IsAlias = true;
                            rangeArg.IsRvalue = false;
                            rangeArg.IsExplicitMove = false;
                            rangeArg.CallerName.clear();
                            std::vector<LLVMBackend::NamedVariable> args{ rangeArg };
                            std::string registeredName;
                            std::string error;
                            if (compiler->verbose)
                                std::cout << std::format(
                                    "[verbose] C++ range-for ADL wrapper request {}\n",
                                    adlScope + "." + name);
                            if (!compiler->RequestCxxFreeFunction(adlScope + "." + name, {}, args,
                                                                  registeredName, error, {}, {}, {},
                                                                  /*adlCall*/ true))
                            {
                                if (freeError.empty()) freeError = error;
                                return std::string();
                            }
                            return registeredName;
                        };
                        freeBeginName = requestFree("begin");
                        if (!freeBeginName.empty()) freeEndName = requestFree("end");
                        if (freeEndName.empty()) freeBeginName.clear();
                    }
                    // No member pair and no ADL begin/end: as C++ refuses it, unless the class
                    // offers CFlat's count() protocol.
                    if (cxxRangeCandidate && !cxxMemberRange && !collNV.TypeAndValue.Pointer
                        && freeBeginName.empty() && !hasMethod("count")
                        && !compiler->CxxClassHasMemberNamed(collTypeName, "count"))
                    {
                        LogErrorContext(iterationStatement, std::format(
                            "cannot range-for over C++ class '{}': it has no begin and end members, "
                            "and argument-dependent lookup finds no usable begin/end ({})",
                            compiler->DisplayCxxClassName(collTypeName),
                            freeError.empty() ? std::string("no C++ import declares them")
                                              : freeError));
                        return;
                    }
                    if (cxxMemberRange && (!hasBegin || !hasEnd) && !hasMethod("count"))
                    {
                        const char* missing = !hasBegin ? "begin" : "end";
                        std::string reason;
                        if (foreignInfo != nullptr)
                            if (auto refused = foreignInfo->refusedMembers.find(missing);
                                refused != foreignInfo->refusedMembers.end())
                                reason = ": " + refused->second;
                        LogErrorContext(iterationStatement, std::format(
                            "cannot range-for over C++ class '{}': its member '{}' cannot be "
                            "called from CFlat{}",
                            compiler->DisplayCxxClassName(collTypeName), missing, reason));
                        return;
                    }
                    const bool freeRange = !freeBeginName.empty();
                    const bool isForeignRangeClass = !isFaceType && !isFixedArray && !isArrayView
                        && ((foreignInfo != nullptr && hasBegin && hasEnd) || freeRange);
                    // RULED 2026-12-05: the C++ container owns its elements and cannot be told a
                    // slot was emptied, so a unique loop variable there would release a live element.
                    if (isForeignRangeClass && HasSoftDeclarationSpecifier(declSpecCtx, "unique"))
                    {
                        LogErrorContext(iterationStatement, std::format(
                            "cannot adopt an element of a C++ container; bind it as a plain pointer "
                            "(loop variable '{}' over '{}' is declared unique)",
                            varName, compiler->DisplayCxxClassName(collTypeName)));
                        return;
                    }

                    if (isForeignRangeClass)
                    {
                        auto makeReceiver = [&]() {
                            LLVMBackend::NamedVariable receiver = collNV;
                            receiver.TypeAndValue.VariableName.clear();
                            receiver.Primary = nullptr;
                            // begin/end are called on the named __range: an lvalue.
                            receiver.IsRvalue = false;
                            receiver.IsExplicitMove = false;
                            return receiver;
                        };

                        // A call result has no stable receiver address until it is bound. Move
                        // only the result marked by this operand's own call, never an ambient
                        // temporary left by a nested expression.
                        const bool collectionIsOuterTemp = collectionRetTemp != nullptr
                            && collNV.Storage == collectionRetTemp
                            && (collectionRetValue == nullptr || collNV.Primary == collectionRetValue
                                || collNV.Primary == nullptr);
                        const bool collectionIsRegisterResult = collectionRetValue != nullptr
                            && collNV.Primary == collectionRetValue;
                        if (collectionIsOuterTemp || collectionIsRegisterResult)
                        {
                            auto collectionType = collNV.TypeAndValue;
                            collectionType.VariableName = "__cflat_range_collection";
                            llvm::Value* collectionStorage = nullptr;
                            if (collectionIsOuterTemp && collectionRetTemp != nullptr
                                && !collectionType.Pointer
                                && compiler->IsForeignNontrivialCxxClass(collectionType.TypeName))
                            {
                                // The sret slot is already a fully constructed range object. Adopt
                                // that slot as the hidden local instead of copy/move-constructing
                                // another object from it.
                                collectionStorage = collectionRetTemp;
                                auto& collectionVariable =
                                    compiler->GetOrCreateStackVariable(collectionType.VariableName);
                                collectionVariable.Storage = collectionStorage;
                                collectionVariable.Primary = nullptr;
                                collectionVariable.BaseType = compiler->GetType(collectionType);
                                collectionVariable.TypeAndValue = collectionType;
                                compiler->RecordMoveGenBind(collectionType.VariableName);
                                compiler->UnregisterOwnedStructTemp(collectionRetTemp);
                            }
                            else
                                collectionStorage = compiler->CreateLocalVariable(collectionType);
                            if (collectionStorage != collectionRetTemp
                                && collectionIsOuterTemp && !collectionType.Pointer
                                && compiler->IsForeignNontrivialCxxClass(collectionType.TypeName))
                            {
                                compiler->EmitCxxCopyOrMoveConstruct(
                                    collectionType.TypeName, collectionStorage, collectionRetTemp,
                                    true, "into a range-for collection");
                                compiler->UnregisterOwnedStructTemp(collectionRetTemp);
                            }
                            else if (collNV.Primary != nullptr)
                                compiler->CreateAssignment(collNV.Primary, collectionStorage);
                            else if (collNV.Storage != nullptr)
                                compiler->CreateAssignment(
                                    compiler->CreateLoad(collNV.BaseType, collNV.Storage), collectionStorage);
                            collNV.Storage = collectionStorage;
                            collNV.Primary = nullptr;
                            collNV.TypeAndValue = collectionType;
                        }
                        else if (collNV.Storage != nullptr && !collNV.TypeAndValue.Pointer
                                 && compiler->IsOwnedTempValue(collNV))
                        {
                            // A constructed temporary (`for (x in R())`) is the object __range
                            // names: adopt its slot as the hidden local, destroyed once at exit.
                            auto collectionType = collNV.TypeAndValue;
                            collectionType.VariableName = "__cflat_range_collection";
                            auto& collectionVariable =
                                compiler->GetOrCreateStackVariable(collectionType.VariableName);
                            collectionVariable.Storage = collNV.Storage;
                            collectionVariable.Primary = nullptr;
                            collectionVariable.BaseType = compiler->GetType(collectionType);
                            collectionVariable.TypeAndValue = collectionType;
                            compiler->RecordMoveGenBind(collectionType.VariableName);
                            compiler->UnregisterOwnedStructTemp(collNV.Storage);
                            collNV.Primary = nullptr;
                            collNV.TypeAndValue = collectionType;
                        }

                        auto materializeIterator = [&](const std::string& name,
                                                       const char* method) -> LLVMBackend::NamedVariable {
                            std::optional<LLVMBackend::TypeAndValue> expectedResult;
                            const std::string& freeName =
                                std::string(method) == "begin" ? freeBeginName : freeEndName;
                            if (freeRange)
                            {
                                if (auto fit = compiler->functionTable.find(freeName);
                                    fit != compiler->functionTable.end() && fit->second.size() == 1)
                                    expectedResult = fit->second.front().ReturnType;
                            }
                            else if (foreignInfo != nullptr)
                            {
                                for (const auto& methodInfo : foreignInfo->directMethods)
                                    if (methodInfo.raw.name == method && methodInfo.params.size() == 1)
                                    {
                                        expectedResult = methodInfo.ret;
                                        break;
                                    }
                                if (!expectedResult.has_value())
                                    for (const auto& base : foreignInfo->bases)
                                        for (const auto& methodInfo : compiler->FindCxxBaseMethods(
                                                 base.name, method))
                                            if (methodInfo.params.size() == 1)
                                            {
                                                expectedResult = methodInfo.ret;
                                                break;
                                            }
                            }
                            compiler->lastCxxRetTemp_ = nullptr;
                            compiler->lastCxxRetValue_ = nullptr;
                            llvm::Value* storage = nullptr;
                            bool directSret = expectedResult.has_value()
                                && !expectedResult->Pointer && !expectedResult->IsAlias
                                && compiler->IsForeignNontrivialCxxClass(expectedResult->TypeName);
                            if (directSret)
                            {
                                expectedResult->VariableName = name;
                                storage = compiler->CreateLocalVariable(*expectedResult);
                                compiler->pendingCxxSretDest_ = storage;
                                compiler->pendingCxxSretTypeName_ = expectedResult->TypeName;
                            }
                            auto* result = freeRange
                                ? compiler->CreateOverloadedFunctionCall(freeName, { makeReceiver() }, true)
                                : isStaticOnly(method)
                                ? compiler->CreateOverloadedFunctionCall(
                                      collNV.TypeAndValue.TypeName + "." + method, {}, true)
                                : compiler->CreateOverloadedFunctionCall(
                                      method, { makeReceiver() }, false, {}, collNV.TypeAndValue.TypeName);
                            auto resultType = compiler->lastCallReturnType;
                            auto* resultTemp = compiler->lastCxxRetTemp_;
                            auto* resultMarker = compiler->lastCxxRetValue_;
                            if (directSret && compiler->pendingCxxSretDest_ != nullptr)
                            {
                                compiler->pendingCxxSretDest_ = nullptr;
                                compiler->pendingCxxSretTypeName_.clear();
                                directSret = false;
                            }
                            if (directSret)
                                resultType = *expectedResult;
                            resultType.VariableName = name;
                            if (storage == nullptr)
                                storage = compiler->CreateLocalVariable(resultType);
                            if (!directSret && resultTemp != nullptr && resultMarker == result
                                && !resultType.Pointer
                                && compiler->IsForeignNontrivialCxxClass(resultType.TypeName))
                            {
                                compiler->EmitCxxCopyOrMoveConstruct(
                                    resultType.TypeName, storage, resultTemp, true,
                                    "into a range-for iterator");
                                compiler->UnregisterOwnedStructTemp(resultTemp);
                            }
                            else if (!directSret && result != nullptr)
                                compiler->CreateAssignment(result, storage);
                            LLVMBackend::NamedVariable out;
                            out.Storage = storage;
                            out.BaseType = compiler->GetType(resultType);
                            out.TypeAndValue = resultType;
                            return out;
                        };

                        auto beginNV = materializeIterator("__cflat_range_begin", "begin");
                        auto endNV = materializeIterator("__cflat_range_end", "end");
                        // The loop calls the iterator's operators by name; project them first.
                        if (!beginNV.TypeAndValue.Pointer
                            && compiler->IsCxxRecord(beginNV.TypeAndValue.TypeName))
                            for (const char* op : { "operator*", "operator++", "operator!=" })
                            {
                                const std::string& iteratorType = beginNV.TypeAndValue.TypeName;
                                compiler->EnsureCxxMemberProjected(iteratorType, op);
                                // A refused operator (operator* returning a reference to a class
                                // not registered yet) is retried as a written `*it` retries it.
                                const auto* iteratorInfo = compiler->GetCxxClassInfo(iteratorType);
                                if (iteratorInfo != nullptr
                                    && iteratorInfo->refusedMembers.count(op) != 0)
                                    compiler->TryBindRefusedCxxMember(iteratorType, op);
                            }

                        // Keep loop control in an empty frame. The iterator and collection locals
                        // live in the outer init frame, so break reaches resume without cleaning
                        // that frame; the resume path emits those destructors exactly once.
                        compiler->InitializeBlock(nullptr, true, blockIncrement, blockResume, blockResume);

                        auto iteratorPointeeType = [](LLVMBackend::TypeAndValue type) {
                            int depth = type.ValuePointerDepth();
                            if (depth > 0) --depth;
                            type.PointerDepth = depth;
                            type.Pointer = depth > 0;
                            type.ElemPointer = depth >= 2;
                            return type;
                        };

                        auto blockInnerElement = [&]() {
                            compiler->InitializeBlock(blockInner, true);

                            auto loadIterator = [&](const LLVMBackend::NamedVariable& iterator) {
                                return compiler->CreateLoad(iterator.BaseType, iterator.Storage);
                            };
                            auto* iteratorValue = loadIterator(beginNV);
                            LLVMBackend::TypeAndValue sourceType;
                            llvm::Value* elementValue = nullptr;
                            llvm::Value* elementStorage = nullptr;
                            bool elementResultIsReference = false;

                            compiler->lastCxxRetTemp_ = nullptr;
                            compiler->lastCxxRetValue_ = nullptr;
                            const auto iterationTempMark = compiler->MarkOwnedTemps();
                            if (beginNV.TypeAndValue.Pointer)
                            {
                                sourceType = iteratorPointeeType(beginNV.TypeAndValue);
                                sourceType.IsArrayView = false;
                                auto* elementType = compiler->GetType(sourceType);
                                elementStorage = iteratorValue;
                                elementValue = compiler->CreateLoad(elementType, elementStorage);
                            }
                            else
                            {
                                LLVMBackend::NamedVariable iteratorArg = beginNV;
                                iteratorArg.TypeAndValue.VariableName.clear();
                                elementValue = compiler->CreateOverloadedFunctionCall(
                                    "operator*", { iteratorArg }, false, {},
                                    beginNV.TypeAndValue.TypeName);
                                sourceType = compiler->lastCallReturnType;
                                auto* elementTemp = compiler->lastCxxRetTemp_;
                                auto* elementMarker = compiler->lastCxxRetValue_;
                                // A T*& result (IsCxxRefToPointer) is the address of the T* slot too.
                                if (sourceType.IsAlias
                                    && (!sourceType.Pointer || sourceType.IsCxxRefToPointer)
                                    && elementValue != nullptr && elementValue->getType()->isPointerTy())
                                {
                                    elementResultIsReference = true;
                                    sourceType.IsAlias = false;
                                    sourceType.IsCxxRefToPointer = false;
                                    llvm::Type* elementType = nullptr;
                                    if (sourceType.IsFunctionPointer)
                                    {
                                        // Fn& carries the reference as Pointer; peel it like
                                        // MaterializeCxxFunctionPointerReference, const as bit 0.
                                        const bool isConstRef = sourceType.CxxConstRef();
                                        sourceType.DropCxxRef();
                                        sourceType.Pointer = false;
                                        sourceType.ElemPointer = false;
                                        sourceType.PointerDepth = 0;
                                        if (isConstRef) sourceType.ConstMask |= 1u;
                                        elementType = compiler->BuildThinFnPtrType(sourceType);
                                    }
                                    else
                                        elementType = compiler->GetType(sourceType);
                                    elementStorage = elementValue;
                                    elementValue = compiler->CreateLoad(elementType, elementStorage);
                                }
                                else if (!sourceType.Pointer && elementValue != nullptr
                                         && elementValue->getType()->isStructTy())
                                {
                                    if (elementTemp != nullptr && elementMarker == elementValue)
                                        elementStorage = elementTemp;
                                    else
                                    {
                                        elementStorage = compiler->CreateAlloca(elementValue->getType());
                                        compiler->CreateAssignment(elementValue, elementStorage);
                                    }
                                }
                            }

                            auto actualElement = elemType;
                            const bool inferElement = actualElement.TypeName.empty()
                                || actualElement.TypeName == "auto";
                            if (inferElement)
                            {
                                const bool borrow = actualElement.IsAlias;
                                static_cast<LLVMBackend::TypeAndValue&>(actualElement) = sourceType;
                                actualElement.IsAlias = borrow;
                            }
                            actualElement.VariableName = varName;
                            if (actualElement.IsAlias)
                            {
                                if (!beginNV.TypeAndValue.Pointer && !elementResultIsReference)
                                {
                                    LogErrorContext(iterationStatement, std::format(
                                        "cannot bind range-for element '{}' by alias: operator* returns '{}' by value; "
                                        "alias requires a C++ reference result",
                                        varName, compiler->DisplayCxxClassName(sourceType.TypeName)));
                                    return;
                                }
                                if (elementStorage == nullptr)
                                {
                                    LogErrorContext(iterationStatement,
                                        "a borrowing range-for element requires an addressable operator* result");
                                    return;
                                }
                                auto& rangeVariable = compiler->GetOrCreateStackVariable(varName);
                                rangeVariable.Storage = elementStorage;
                                rangeVariable.Primary = nullptr;
                                rangeVariable.BaseType = compiler->GetType(actualElement);
                                rangeVariable.TypeAndValue = actualElement;
                                rangeVariable.IsAliasBorrow = true;
                                rangeVariable.IsOwning = false;
                                compiler->RecordMoveGenBind(varName);
                            }
                            else
                            {
                                auto* elementAlloca = compiler->CreateLocalVariable(actualElement);
                                const auto* elementInfo = compiler->GetCxxClassInfo(actualElement.TypeName);
                                const auto* elementCopyCtor = elementInfo == nullptr
                                    ? nullptr : compiler->FindCxxCopyCtor(actualElement.TypeName);
                                const bool copyCtorDeleted = elementInfo != nullptr
                                    && (elementInfo->hasDeletedCopyCtor
                                        || (elementCopyCtor != nullptr && elementCopyCtor->isDeleted));
                                if (elementInfo != nullptr && !actualElement.Pointer
                                    && (copyCtorDeleted
                                        || (!elementInfo->hasTrivialCopyCtor && elementCopyCtor == nullptr)))
                                {
                                    LogErrorContext(iterationStatement, std::format(
                                        "cannot bind C++ move-only element '{}' by value in a range-for; "
                                        "use 'alias {}' to borrow it",
                                        compiler->DisplayCxxClassName(actualElement.TypeName),
                                        compiler->DisplayCxxClassName(actualElement.TypeName)));
                                    return;
                                }
                                if (elementInfo != nullptr && !actualElement.Pointer
                                    && !elementInfo->hasTrivialCopyCtor)
                                {
                                    if (elementStorage == nullptr)
                                    {
                                        LogErrorContext(iterationStatement,
                                            "a C++ range-for element has no addressable source for copy construction");
                                        return;
                                    }
                                    compiler->EmitCxxCopyOrMoveConstruct(
                                        actualElement.TypeName, elementAlloca, elementStorage, false,
                                        "a range-for element");
                                }
                                else if (elementValue != nullptr)
                                    compiler->CreateAssignment(elementValue, elementAlloca);
                            }

                            compiler->HoldOwnedTempsSince(iterationTempMark, compiler->stackNamedVariable.size() - 1);
                            RangeForContext rangeCtx;
                            rangeCtx.variableName = varName;
                            rangeCtx.collection = collNV;
                            rangeCtx.collectionStorage = collNV.Storage;
                            rangeCtx.elementStorage = elementStorage;
                            rangeCtx.elementBaseType = compiler->GetType(actualElement);
                            rangeCtx.elementType = actualElement;
                            rangeCtx.elementDeclaredUnique = HasSoftDeclarationSpecifier(declSpecCtx, "unique");
                            rangeForStack_.push_back(std::move(rangeCtx));
                            compiler->RecordMoveGenBind(varName);
                            PrepareLoopConditionalDropFlags(bodyStmt);
                            ParseControlledBody(bodyStmt);
                            rangeForStack_.pop_back();
                            compiler->CreateContinueCall();
                            compiler->CreateBlockBreak(nullptr, true);
                        };

                        auto loadIterator = [&](const LLVMBackend::NamedVariable& iterator) {
                            return compiler->CreateLoad(iterator.BaseType, iterator.Storage);
                        };

                        holdHeaderTemps();
                        compiler->CreateBlockBreak(blockCond, false);
                        compiler->InitializeBlock(blockCond, false);
                        auto* beginValue = loadIterator(beginNV);
                        auto* endValue = loadIterator(endNV);
                        compiler->lastCxxRetTemp_ = nullptr;
                        compiler->lastCxxRetValue_ = nullptr;
                        auto* rangeCondition = TryBinaryOperatorOverload(
                            beginValue, "!=", endValue, iterationStatement, nullptr,
                            endNV.TypeAndValue.PointerDepth, endNV.TypeAndValue.ElemPointer,
                            beginNV.Storage, endNV.Storage, true, true, false, false,
                            beginNV.TypeAndValue.TypeName, endNV.TypeAndValue.TypeName);
                        if (rangeCondition == nullptr && beginValue != nullptr && endValue != nullptr
                            && beginValue->getType()->isPointerTy() && endValue->getType()->isPointerTy())
                            rangeCondition = compiler->builder->CreateICmpNE(beginValue, endValue, "range.ne");
                        compiler->FlushOwnedTemps();
                        compiler->CreateConditionJump(rangeCondition, blockInner, blockResume);
                        blockInnerElement();

                        compiler->InitializeBlock(blockIncrement, false);
                        if (beginNV.TypeAndValue.Pointer)
                        {
                            auto beginPointee = iteratorPointeeType(beginNV.TypeAndValue);
                            auto* elementType = compiler->GetType(beginPointee);
                            auto* current = compiler->CreateLoad(beginNV.BaseType, beginNV.Storage);
                            compiler->builder->CreateStore(
                                compiler->builder->CreateInBoundsGEP(
                                    elementType, current, compiler->builder->getInt64(1), "range.next"),
                                beginNV.Storage);
                        }
                        else
                        {
                            LLVMBackend::NamedVariable iteratorArg = beginNV;
                            iteratorArg.TypeAndValue.VariableName.clear();
                            compiler->lastCxxRetTemp_ = nullptr;
                            compiler->lastCxxRetValue_ = nullptr;
                            compiler->CreateOverloadedFunctionCall(
                                "operator++", { iteratorArg }, false, {},
                                beginNV.TypeAndValue.TypeName);
                        }
                        compiler->FlushOwnedTemps();
                        compiler->CreateBlockBreak(blockCond, false);

                        compiler->InitializeBlock(blockResume, false);
                        compiler->CreateBlockBreak(nullptr, true);
                        compiler->CreateBlockBreak(nullptr, true);
                        return;
                    }

                    int dataFieldIndex = -1;
                    int sizeFieldIndex = -1;
                    // list<T> / array<T> header, held directly or reached through one pointer (a `list<T>*` param).
                    llvm::Type* headerStructType = nullptr;
                    bool headerThroughPointer = false;
                    if (isDirectContainer && !isFaceType && !isFixedArray && !isArrayView && collNV.BaseType)
                    {
                        if (collNV.BaseType->isStructTy())
                            headerStructType = collNV.BaseType;
                        else if (collNV.BaseType->isPointerTy() && collNV.TypeAndValue.Pointer
                            && collNV.TypeAndValue.PointerDepth <= 1 && !collNV.TypeAndValue.IsArrayView
                            && (collNV.Storage != nullptr || collNV.Primary != nullptr))
                        {
                            auto headerTv = collNV.TypeAndValue;
                            headerTv.Pointer = false;
                            headerTv.PointerDepth = 0;
                            if (auto* headerTy = compiler->GetType(headerTv);
                                headerTy != nullptr && headerTy->isStructTy())
                            {
                                headerStructType = headerTy;
                                headerThroughPointer = true;
                                // Evaluate the range pointer once: count()/get() and the slot read this value. A
                                // storage-only global pointer was passed as its own address (zero iterations).
                                if (collNV.Primary == nullptr)
                                    collNV.Primary = compiler->builder->CreateLoad(
                                        compiler->builder->getPtrTy(), collNV.Storage, "rangecollptr");
                            }
                        }
                    }
                    if (headerStructType != nullptr)
                    {
                        auto data = compiler->GetDataStructure(collNV.TypeAndValue.TypeName);
                        for (size_t i = 0; i < data.StructFields.size(); ++i)
                            if ((MangledBase(collNV.TypeAndValue.TypeName) == "list"
                                    ? data.StructFields[i].VariableName == "_data"
                                    : data.StructFields[i].VariableName == "_ptr")
                                && data.StructFields[i].Pointer)
                            {
                                dataFieldIndex = (int)i;
                                break;
                            }
                        const std::string containerBase(MangledBase(collNV.TypeAndValue.TypeName));
                        const std::string sizeName = containerBase == "list" ? "_size"
                            : containerBase == "array" ? "_len" : "";
                        for (size_t i = 0; i < data.StructFields.size() && !sizeName.empty(); ++i)
                            if (data.StructFields[i].VariableName == sizeName)
                            {
                                sizeFieldIndex = (int)i;
                                break;
                            }
                    }

                    // An enum compares as its backing primitive, as the declaration does.
                    auto valueName = [&](const LLVMBackend::TypeAndValue& tv) {
                        const std::string name = compiler->ResolveTypeAlias(tv.TypeName);
                        std::string backing = compiler->GetEnumBackingType(name);
                        if (backing.empty()) backing = tv.Rare.get().EnumBacking;
                        // Canonical primitive words (i32 = int) so a loop name and a slot name compare equal.
                        return CanonicalPrimitiveTypeName(
                            backing.empty() ? name : compiler->ResolveTypeAlias(backing));
                    };
                    // One descriptor of a for-in element, built from whatever the loop reads it from (FORPTR).
                    struct ForInElement
                    {
                        LLVMBackend::TypeAndValue type;   // the slot's own type: what a load reads
                        std::string name;                 // value name; an owning slot names its pointee
                        std::string pointee;              // T of a unique<T> / std::unique_ptr<T> slot
                        std::optional<LLVMBackend::TypeAndValue> signature; // function value elements
                        int depth = 0;                    // pointer levels of the value
                        bool handedOver = false;          // get() gives the owner away: the loop variable must own
                    };
                    enum class ForInBind { Same, Numeric, BoolTest, IfaceBox, Refuse };
                    auto signatureOf = [&](const LLVMBackend::TypeAndValue& tv) -> const LLVMBackend::TypeAndValue* {
                        if (!tv.Rare.get().FuncPtrReturnTypeName.empty()) return &tv;
                        return compiler->GetEncodedClosureType(tv.TypeName);
                    };
                    auto setPointerLevels = [](LLVMBackend::TypeAndValue& tv, int depth) {
                        tv.Pointer = depth > 0;
                        tv.ElemPointer = depth >= 2;
                        tv.PointerDepth = depth >= 3 ? depth : 0;
                    };
                    // A mangled generic argument carries each pointer level as a ".p$" prefix.
                    auto stripPointers = [](std::string& name) {
                        constexpr std::string_view ptrPrefix = ".p$";
                        int depth = 0;
                        for (; name.starts_with(ptrPrefix); ++depth) name.erase(0, ptrPrefix.size());
                        return depth;
                    };
                    // `drop` is 1 when `slot` is the data pointer the element is read through.
                    auto describeElement = [&](LLVMBackend::TypeAndValue slot, int drop) {
                        ForInElement element;
                        const int levels = slot.IsCxxRef() ? slot.CxxReferentLevel() : slot.ValuePointerDepth();
                        element.depth = std::max(0, stripPointers(slot.TypeName) + levels - drop);
                        setPointerLevels(slot, element.depth);
                        slot.IsAlias = false;
                        if (element.depth == 0) slot.IsInterfacePointer = false;
                        if (const auto* signature = signatureOf(slot)) element.signature = *signature;
                        element.type = slot;
                        element.name = valueName(slot);
                        if (element.depth > 0 || element.signature) return element;
                        // A default-deleter std::unique_ptr<T> owns its pointee as unique<T> does.
                        std::string pointee = compiler->IsCoreUniqueType(slot.TypeName)
                            ? MangledGenericArgument(*compiler, slot.TypeName, 0)
                            : compiler->CxxUniquePtrPointee(slot.TypeName);
                        TypeSpelling spelled;
                        // std::unique_ptr<T[]> holds no T*, so it stays spelled whole.
                        if (pointee.empty() || (DemangleType(*compiler, pointee, spelled) && spelled.view))
                            return element;
                        element.depth = stripPointers(pointee);
                        element.pointee = pointee;
                        LLVMBackend::TypeAndValue pointeeTV;
                        pointeeTV.TypeName = pointee;
                        element.name = valueName(pointeeTV);
                        // An owned interface element is the interface value itself, not a pointer to it.
                        if (compiler->FindInterface(pointee) == nullptr) ++element.depth;
                        return element;
                    };
                    // The one rule: same type, or a conversion the binding performs; anything else is refused.
                    auto judgeElement = [&](const ForInElement& element) {
                        if (elemType.TypeName == "auto") return ForInBind::Same;
                        const auto* loopSignature = signatureOf(elemType);
                        const int loopDepth = elemType.ValuePointerDepth();
                        // A pointer to a function value is still a pointer: void* and bool take it below.
                        if (loopSignature != nullptr || (element.signature && element.depth == 0))
                        {
                            // A function value binds in place: same kind, and the declaration's signature rule.
                            if (loopSignature == nullptr || !element.signature || loopDepth != element.depth)
                                return ForInBind::Refuse;
                            LLVMBackend::TypeAndValue loopTV = *loopSignature;
                            LLVMBackend::NamedVariable slotNV;
                            slotNV.TypeAndValue = *element.signature;
                            setPointerLevels(loopTV, 0);
                            setPointerLevels(slotNV.TypeAndValue, 0);
                            const bool same = loopTV.IsThinFnPtr() == slotNV.TypeAndValue.IsThinFnPtr()
                                && compiler->DescribeFuncPtrValueMismatch(loopTV, slotNV.TypeAndValue).empty()
                                && compiler->FuncPtrValueOwnershipReason(slotNV.TypeAndValue, loopTV).empty()
                                && compiler->DescribeFuncPtrConstMismatch(loopTV, slotNV).empty();
                            return same ? ForInBind::Same : ForInBind::Refuse;
                        }
                        const std::string loopName = valueName(elemType);
                        if (loopDepth == element.depth && loopName == element.name) return ForInBind::Same;
                        // The owning type itself, spelled whole (`std.unique_ptr<T>`, `unique T*` on a C++ T).
                        if (!element.pointee.empty() && loopDepth == 0 && loopName == valueName(element.type))
                            return ForInBind::Same;
                        if (loopName == "void" && loopDepth == 1 && element.depth >= 1) return ForInBind::Same;
                        if (loopDepth != 0) return ForInBind::Refuse;
                        if (loopName == "bool" && element.depth >= 1) return ForInBind::BoolTest;
                        // A box only borrows, so an element handed over would leak.
                        if (elemType.IsInterface && element.depth == 1 && !element.handedOver
                            && compiler->StructImplementsInterface(element.name, loopName))
                            return ForInBind::IfaceBox;
                        if (element.depth == 0 && element.pointee.empty() && !elemType.IsArrayView
                            && LLVMBackend::IsPrimitiveTypeName(element.name)
                            && LLVMBackend::IsPrimitiveTypeName(loopName))
                            return ForInBind::Numeric;
                        return ForInBind::Refuse;
                    };
                    // A function type as written, 'move' parameters included: they can be the whole difference.
                    auto spellCallable = [&](const LLVMBackend::TypeAndValue& signature, int depth) {
                        return std::format("{}<{}>{}", signature.IsThinFnPtr() ? "function" : "Lambda",
                            compiler->FuncPtrSpellingOf(signature, true), std::string(depth, '*'));
                    };
                    const std::string loopShown = signatureOf(elemType) != nullptr
                        ? spellCallable(*signatureOf(elemType), elemType.ValuePointerDepth()) : shownElemType;
                    auto reportElement = [&](const ForInElement& element) {
                        const ForInBind bind = judgeElement(element);
                        if (bind == ForInBind::Numeric && elemType.IsAlias)
                            LogErrorContext(iterationStatement, std::format(
                                "loop variable '{0}' of type '{1}' does not match the element type '{2}' "
                                "- an alias loop variable must spell the element type ('alias {2} {0}')",
                                varName, loopShown, element.name));
                        if (bind != ForInBind::Refuse) return bind;
                        LLVMBackend::TypeAndValue shown = element.type;
                        if (!element.pointee.empty())
                        {
                            // An owned element is declared as the raw pointer (an interface as the value).
                            shown = {};
                            shown.TypeName = element.pointee;
                            stripPointers(shown.TypeName);
                            setPointerLevels(shown, element.depth);
                        }
                        const std::string elementShown = element.signature
                            ? spellCallable(*element.signature, element.depth) : SpellType(*compiler, shown);
                        LogErrorContext(iterationStatement, std::format(
                            "loop variable '{0}' of type '{1}' does not match the element type '{2}' "
                            "- declare it as '{2} {0}'", varName, loopShown, elementShown));
                        return bind;
                    };

                    // A fixed array or view reads its own element; a primitive of another type converts by
                    // assignment (the copy path below).
                    LLVMBackend::TypeAndValue slotTV;
                    if (isFixedArray || isArrayView)
                        slotTV.TypeName = valueName(collNV.TypeAndValue);
                    const std::string loopName = valueName(elemType);
                    const bool primitiveMismatch = (isFixedArray || isArrayView)
                        && collNV.TypeAndValue.ElementPointerDepth() == 0 && !elemType.IsArrayView
                        && elemType.ValuePointerDepth() == 0 && LLVMBackend::IsPrimitiveTypeName(slotTV.TypeName)
                        && LLVMBackend::IsPrimitiveTypeName(loopName) && slotTV.TypeName != loopName;
                    if (primitiveMismatch && elemType.IsAlias)
                        LogErrorContext(iterationStatement, std::format(
                            "loop variable '{0}' of type '{1}' does not match the element type '{2}' "
                            "- an alias loop variable must spell the element type ('alias {2} {0}')",
                            varName, shownElemType, slotTV.TypeName));
                    // The type a slot is read at: the loop variable's own, or the slot's when converting.
                    const LLVMBackend::TypeAndValue& readTV = primitiveMismatch ? slotTV : elemType;
                    // Fixed-array and view legs read the element at its own stride: the loop variable
                    // must accept what `T e = a[i];` accepts (enum by backing type, void* over any
                    // pointer element, a row of a 2-D array by an array view).
                    if (isFixedArray || isArrayView)
                    {
                        const auto& collTV = collNV.TypeAndValue;
                        const int collElemDepth = collTV.ElementPointerDepth();
                        const std::string collElemName = valueName(collTV);
                        // Base spelling of the element (no outer or inner dimensions).
                        LLVMBackend::TypeAndValue baseTV = collTV;
                        baseTV.ConstArraySize = 0;
                        if (baseTV.Rare.engaged()) baseTV.Rare.mut().ConstInnerDimensions.clear();
                        baseTV.IsArrayView = false;
                        baseTV.Pointer = collElemDepth > 0;
                        baseTV.ElemPointer = collElemDepth >= 2;
                        baseTV.PointerDepth = collElemDepth >= 3 ? collElemDepth : 0;
                        const std::string baseSpelled = SpellType(*compiler, baseTV);
                        if (elemType.TypeName != "auto" && !collTV.Rare.get().ConstInnerDimensions.empty()
                            && isFixedArray)
                        {
                            // The element spells every inner dimension: 'int[3][4]' for int[2][3][4].
                            std::string rowSpelled = baseSpelled;
                            for (uint64_t dim : collTV.Rare.get().ConstInnerDimensions)
                                rowSpelled += std::format("[{}]", dim);
                            // A 2-D array's element is a ROW: only an array view of its base binds it.
                            // A 3-D element is no row: `T[] r` would be unsized, so nothing binds it.
                            const bool multiDim = collTV.Rare.get().ConstInnerDimensions.size() > 1;
                            const bool rowOk = !multiDim && elemType.IsArrayView && loopName == collElemName
                                && elemType.ElementPointerDepth() == collElemDepth;
                            if (!rowOk && multiDim)
                                LogErrorContext(iterationStatement, std::format(
                                    "loop variable '{0}' of type '{1}' does not match the element type "
                                    "'{2}' (a 3-D row) - index the array instead",
                                    varName, shownElemType, rowSpelled));
                            else if (!rowOk)
                                LogErrorContext(iterationStatement, std::format(
                                    "loop variable '{0}' of type '{1}' does not match the element type "
                                    "'{2}' (a row) - declare it as '{3}[] {0}'",
                                    varName, shownElemType, rowSpelled, baseSpelled));
                        }
                        else
                        {
                            const bool voidPointer = loopName == "void" && elemType.ValuePointerDepth() == 1
                                && collElemDepth >= 1;
                            const bool bothPrimitive = LLVMBackend::IsPrimitiveTypeName(collElemName)
                                && LLVMBackend::IsPrimitiveTypeName(loopName);
                            // Function value elements all share one name: compare their signatures too.
                            ForInElement arrayElement;
                            arrayElement.type = baseTV;
                            arrayElement.name = collElemName;
                            if (const auto* signature = signatureOf(baseTV)) arrayElement.signature = *signature;
                            arrayElement.depth = collElemDepth;
                            const bool callableMismatch = arrayElement.signature.has_value()
                                && judgeElement(arrayElement) == ForInBind::Refuse;
                            const bool depthMismatch = callableMismatch || (elemType.TypeName != "auto" && !voidPointer
                                && (elemType.ValuePointerDepth() != collElemDepth
                                    || (loopName != collElemName && (collElemDepth > 0 || !bothPrimitive))));
                            if (depthMismatch && (collTV.IsUnique || compiler->IsCoreUniqueType(collTV.TypeName))
                                && collElemDepth == 0 && elemType.ValuePointerDepth() >= 1)
                            {
                                // The owned element is not a loop-borrowable pointer; say what does work.
                                LLVMBackend::TypeAndValue pointeeTV;
                                pointeeTV.TypeName = compiler->IsCoreUniqueType(collTV.TypeName)
                                    ? MangledGenericArgument(*compiler, collTV.TypeName, 0) : collTV.TypeName;
                                LogErrorContext(iterationStatement, std::format(
                                    "loop variable '{0}' of type '{1}' does not match the element type '{2}' "
                                    "- a for-in over unique elements does not bind a raw pointer; index the "
                                    "array instead ('{3}* {0} = a[i];')", varName, shownElemType,
                                    baseSpelled, SpellType(*compiler, pointeeTV)));
                            }
                            else if (callableMismatch)
                                reportElement(arrayElement);
                            else if (depthMismatch)
                                LogErrorContext(iterationStatement, std::format(
                                    "loop variable '{0}' of type '{1}' does not match the element type '{2}' "
                                    "- declare it as '{2} {0}'", varName, shownElemType, baseSpelled));
                        }
                    }

                    // A loop that reads the data pointer knows its element here; get() tells it at the call.
                    ForInElement element;
                    ForInBind bind = ForInBind::Same;
                    if (dataFieldIndex >= 0 && !isFixedArray && !isArrayView)
                    {
                        const auto data = compiler->GetDataStructure(collNV.TypeAndValue.TypeName);
                        element = describeElement(data.StructFields[(size_t)dataFieldIndex], 1);
                        bind = reportElement(element);
                    }

                    // Call count() once and cache it
                    llvm::Value* countVal = nullptr;
                    llvm::Value* ifacePtr = nullptr;
                    if (isFixedArray)
                    {
                        auto* arrTy = llvm::cast<llvm::ArrayType>(collNV.BaseType);
                        countVal = compiler->builder->getInt32((uint32_t)arrTy->getNumElements());
                    }
                    else if (isArrayView)
                    {
                        countVal = compiler->LoadRawArrayLength(collNV);
                        const LLVMBackend::RawArrayLengthState collState =
                            compiler->RawArrayLengthStateOf(collNV);
                        if (countVal == nullptr || !collState.Known)
                        {
                            if (countVal != nullptr && collState.Available
                                && !collState.SourceParams.empty())
                            {
                                for (size_t index : collState.SourceParams)
                                    compiler->RequireCurrentFunctionArrayViewCountParameter(index);
                            }
                            else
                                LogErrorContext(iterationStatement,
                                    "cannot range-for over an array view whose length is unknown");
                        }
                        if (countVal != nullptr && countVal->getType() != compiler->builder->getInt32Ty())
                            countVal = compiler->builder->CreateIntCast(
                                countVal, compiler->builder->getInt32Ty(), false, "viewcount");
                    }
                    else if (isFaceType)
                    {
                        ifacePtr = collNV.Storage;
                        if (!ifacePtr)
                        {
                            auto fatTy = compiler->GetFatPtrType();
                            ifacePtr = compiler->CreateAlloca(fatTy);
                            compiler->CreateAssignment(collNV.Primary, ifacePtr);
                        }
                        countVal = compiler->CallInterfaceMethod(ifacePtr, collNV.TypeAndValue.TypeName, "count", {},
                            nullptr, &collNV);
                    }
                    else
                    {
                        LLVMBackend::NamedVariable selfArg = collNV;
                        selfArg.TypeAndValue.VariableName = "";
                        countVal = compiler->CreateOverloadedFunctionCall("count", { selfArg });
                    }

                    auto* i32Ty = compiler->builder->getInt32Ty();

                    // `i < (int)u.count()`: a wider or narrower count() (size_t) is converted to the index type.
                    if (countVal != nullptr && countVal->getType() != i32Ty)
                    {
                        const LLVMBackend::TypeAndValue countType = compiler->lastCallReturnType;
                        if (countVal->getType()->isIntegerTy())
                            countVal = compiler->builder->CreateIntCast(countVal, i32Ty,
                                !countVal->getType()->isIntegerTy(1) && countType.IsUnsignedInteger() == -1, "count");
                        else
                        {
                            const std::string subject = std::format("'{}.count'", collExprCtx->getText());
                            if (countVal->getType()->isVoidTy())
                                ReportVoidResultConsumed(iterationStatement, subject);
                            else
                                LogErrorContext(iterationStatement, std::format(
                                    "call to {} does not return an integer, so it cannot count a range 'for'", subject));
                            return;
                        }
                    }

                    auto countAlloca = compiler->CreateAlloca(i32Ty);
                    compiler->builder->CreateStore(countVal, countAlloca);

                    auto indexAlloca = compiler->CreateAlloca(i32Ty);
                    compiler->builder->CreateStore(compiler->builder->getInt32(0), indexAlloca);

                    // `break` frees frames down to the first resume frame: this one keeps the bound collection
                    // and the header's temporaries out of that walk, so only the loop exit (or a return) frees them.
                    holdHeaderTemps();
                    compiler->InitializeBlock(nullptr, true, blockIncrement, blockResume, blockResume);
                    const bool userGet = !isFixedArray && !isArrayView && dataFieldIndex < 0;
                    auto emitUserGet = [&](const LLVMBackend::NamedVariable& index) -> llvm::Value* {
                        if (isFaceType)
                            return compiler->CallInterfaceMethod(ifacePtr, collNV.TypeAndValue.TypeName, "get",
                                { index }, nullptr, &collNV);
                        LLVMBackend::NamedVariable selfArg = collNV;
                        selfArg.TypeAndValue.VariableName = "";
                        return compiler->CreateOverloadedFunctionCall("get", { selfArg, index });
                    };
                    auto loadIndex = [&]() {
                        LLVMBackend::NamedVariable index;
                        index.Primary = compiler->CreateLoad(indexAlloca);
                        index.BaseType = i32Ty;
                        index.TypeAndValue.TypeName = "int";
                        return index;
                    };
                    // FORMOVE: an owned or class-value get() result is bound by `T x = src.get(i);` itself.
                    bool declaredElement = false;
                    bool boolTestsOwner = false;
                    if (userGet)
                    {
                        // A get() whose result type nothing has named yet is requested as `r.get(i)` requests it.
                        if (!isFaceType && compiler->IsCxxRecord(collNV.TypeAndValue.TypeName))
                            compiler->TryBindRefusedCxxMember(collNV.TypeAndValue.TypeName, "get");
                        LLVMBackend::TypeAndValue getRet;
                        EvaluateOperandTypeOnly([&] {
                            if (emitUserGet(loadIndex()) != nullptr) getRet = compiler->lastCallReturnType;
                            return LLVMBackend::NamedVariable{};
                        });
                        if (!getRet.Pointer && !getRet.TypeName.empty()
                            && compiler->ResolveTypeAlias(getRet.TypeName) == "void")
                        {
                            const std::string callee = collExprCtx->getText() + ".get";
                            ReportVoidResultConsumed(iterationStatement,
                                callee.size() > 40 ? std::string("the call") : std::format("'{}'", callee));
                            return;
                        }
                        if (!getRet.TypeName.empty())
                        {
                            // An unknown written type is reported as itself, before the element is judged.
                            if (elemType.TypeName != "auto") compiler->GetType(elemType);
                            element = describeElement(getRet, 0);
                            element.handedOver = getRet.IsMove || (!getRet.IsAlias && !element.pointee.empty());
                            bind = reportElement(element);
                            const bool borrowed = getRet.IsAlias || getRet.IsCxxRefToPointer;
                            const bool classValue = getRet.ValuePointerDepth() == 0 && !getRet.IsArrayView
                                && !getRet.IsFunctionPointer && !compiler->IsInterfaceType(getRet.TypeName)
                                && (compiler->IsCxxRecord(getRet.TypeName)
                                    || compiler->GetDataStructure(getRet.TypeName).StructType != nullptr);
                            // C++ has no `bool b = owner;`, so a bool test of a C++ owner stays a borrowed null test.
                            const bool cxxOwnerTest = bind == ForInBind::BoolTest && !element.pointee.empty()
                                && (compiler->IsCxxRecord(element.type.TypeName)
                                    || !compiler->CxxUniquePtrPointee(element.type.TypeName).empty());
                            declaredElement = !borrowed && !cxxOwnerTest
                                && (getRet.IsMove || getRet.IsUnique || !element.pointee.empty() || classValue);
                            boolTestsOwner = declaredElement && bind == ForInBind::BoolTest;
                            if (elemType.TypeName == "auto")
                            {
                                static_cast<LLVMBackend::TypeAndValue&>(elemType) = getRet;
                                elemType.IsMove = false;
                                elemType.IsAlias = false;
                                elemType.VariableName = varName;
                            }
                        }
                    }

                    // A borrowing loop var bit-copies the element; an owning raw pointer has no
                    // owned bit to clear, so the once-only dtor at forRangeResume double-frees.
                    const bool elemIsCoreUnique = compiler->IsCoreUniqueType(elemType.TypeName);
                    const bool elemIsUniqueAttribute =
                        compiler->HasTypeAnnotation(elemType.TypeName, "unique");
                    std::string ownedFieldPath;
                    if (!declaredElement && !elemType.Pointer && !elemType.IsArrayView && !elemType.IsInterface
                        && !compiler->IsInterfaceType(elemType.TypeName)
                        && compiler->TypeOwnsUniquePointer(elemType.TypeName, &ownedFieldPath))
                    {
                        if (elemIsCoreUnique || elemIsUniqueAttribute)
                        {
                            compiler->LogUniqueCopyError(elemType.TypeName);
                            return;
                        }
                        const std::string boundType = SpellType(*compiler, elemType);
                        LogErrorContext(iterationStatement, std::format(
                            "cannot bind loop variable '{}' of '{}' by value in a range 'for': field "
                            "'{}.{}' is 'unique', so '{}' owns a raw pointer that a by-value copy would "
                            "share. The loop variable is destructed once when the loop exits and would "
                            "free the pointee the collection still owns. Iterate by index and read the "
                            "element in place instead (for (int i = 0; i < N; i++) ... coll[i]).",
                            varName, boundType, boundType, ownedFieldPath, boundType));
                        return;
                    }

                    // Keep the element binding in the range scope, which the collection temp adds.
                    llvm::Value* elemAlloca = nullptr;
                    if (!declaredElement)
                    {
                        elemAlloca = compiler->CreateLocalVariable(elemType);
                        compiler->GetOrCreateStackVariable(varName).IsRangeForBorrow = true;
                    }

                    compiler->CreateBlockBreak(blockCond, false);

                    // Condition: i < count
                    compiler->InitializeBlock(blockCond, false);
                    auto iVal   = compiler->CreateLoad(indexAlloca);
                    auto cntVal = compiler->CreateLoad(countAlloca);
                    auto cond   = compiler->builder->CreateICmpSLT(iVal, cntVal);
                    compiler->CreateConditionJump(cond, blockInner, blockResume);

                    // Inner block: load element, run body
                    compiler->InitializeBlock(blockInner, false);

                    LLVMBackend::NamedVariable indexNV;
                    indexNV.Primary  = compiler->CreateLoad(indexAlloca);
                    indexNV.BaseType = i32Ty;
                    indexNV.TypeAndValue.TypeName = "int";

                    llvm::Value* elemVal = nullptr;
                    llvm::Value* elemStorage = nullptr;
                    llvm::Value* rangeCollectionValue = nullptr;
                    llvm::Value* rangeHeaderStorage = nullptr;
                    bool sourceUnsigned = primitiveMismatch && slotTV.IsUnsignedInteger() != -1;
                    bool convertedCopy = primitiveMismatch;
                    // The element lives at `address`, or get() handed it out as `value`.
                    auto bindElement = [&](llvm::Value* address, llvm::Value* value) {
                        if (bind == ForInBind::Same)
                        {
                            elemVal = value;
                            if (address == nullptr) return;
                            // A 1-index GEP typed as the loop variable: reads and stores take the element arm.
                            elemStorage = compiler->builder->CreateGEP(compiler->GetType(elemType), address,
                                compiler->builder->getInt64(0), "rangeelemptr");
                            elemVal = compiler->builder->CreateLoad(
                                compiler->GetType(elemType), elemStorage, "rangeelem");
                            elemVal = compiler->ClearStringOwnedBit(elemVal);
                            elemVal = compiler->ClearStructOwnedBits(elemVal, elemType.TypeName);
                            return;
                        }
                        // A converting bind is a copy: the loop variable has no live slot.
                        convertedCopy = true;
                        if (bind == ForInBind::Numeric)
                        {
                            LLVMBackend::TypeAndValue source;
                            source.TypeName = element.name;
                            sourceUnsigned = source.IsUnsignedInteger() != -1;
                            elemVal = address == nullptr ? value : compiler->builder->CreateLoad(
                                compiler->GetType(element.type), address, "rangeelemraw");
                            return;
                        }
                        // A pointer (or owning) slot, read as its raw pointer.
                        auto* slotPtrTy = compiler->builder->getPtrTy();
                        if (address == nullptr && value != nullptr && value->getType()->isStructTy())
                        {
                            address = compiler->CreateAlloca(value->getType());
                            compiler->builder->CreateStore(value, address);
                        }
                        llvm::Value* rawPtr = address == nullptr ? value
                            : compiler->builder->CreateLoad(slotPtrTy, address, "rangeelemptr");
                        if (rawPtr == nullptr) { elemVal = nullptr; return; }
                        if (bind == ForInBind::BoolTest)
                        {
                            elemVal = compiler->builder->CreateIsNotNull(rawPtr, "rangeelemnn");
                            return;
                        }
                        LLVMBackend::NamedVariable boxArg;
                        boxArg.TypeAndValue.TypeName = element.pointee.empty() ? element.type.TypeName : element.pointee;
                        boxArg.TypeAndValue.Pointer = true;
                        boxArg.Primary = rawPtr;
                        elemVal = compiler->CoerceArgToInterface(boxArg, rawPtr, loopName, "a for-in element");
                    };
                    // `src` and `idx` name the collection and the counter only while the element is declared.
                    auto declareElement = [&]() {
                        compiler->InitializeBlock(nullptr, true);  // the iteration's frame
                        LLVMBackend::NamedVariable source = collNV;
                        if (isFaceType)
                        {
                            source.Storage = ifacePtr;
                            source.Primary = nullptr;
                        }
                        else if (source.Storage == nullptr && source.Primary != nullptr)
                        {
                            source.Storage = compiler->CreateAlloca(source.Primary->getType());
                            compiler->builder->CreateStore(source.Primary, source.Storage);
                        }
                        source.TypeAndValue.VariableName = "__forin_src";
                        source.CallerName.clear();
                        source.FieldName.clear();
                        source.IsOwning = source.IsOwningStruct = source.OwnsInterfaceBox = false;
                        compiler->SetStackVariable("__forin_src", std::move(source));
                        LLVMBackend::NamedVariable index;
                        index.TypeAndValue.TypeName = "int";
                        index.TypeAndValue.VariableName = "__forin_idx";
                        index.BaseType = i32Ty;
                        index.Storage = indexAlloca;
                        compiler->SetStackVariable("__forin_idx", std::move(index));

                        // A unique<T> has a get() of its own: name the held collection's.
                        const bool heldByUnique = !isFaceType && !collNV.TypeAndValue.Pointer
                            && compiler->IsCoreUniqueType(collNV.TypeAndValue.TypeName);
                        const std::string getCall = std::string(" = ")
                            + (heldByUnique ? "(*__forin_src)" : "__forin_src") + ".get(__forin_idx)";
                        auto* nameToken = varNameTok->getSymbol();
                        if (boolTestsOwner)
                        {
                            // `bool x = get(i);` would drop the owner: hold it in an `auto` local first.
                            {
                                struct Hidden
                                {
                                    bool& flag;
                                    ~Hidden() { flag = false; }
                                } hidden{ compiler->declaringHiddenLocal_ };
                                hidden.flag = true;
                                DeclareForInElement(iterationStatement, nameToken, nullptr,
                                    "auto __forin_own" + getCall + ";");
                            }
                            DeclareForInElement(iterationStatement, nameToken, declSpecCtx, varName + " = __forin_own");
                        }
                        else
                            DeclareForInElement(iterationStatement, nameToken, declSpecCtx, varName + getCall);
                        compiler->stackNamedVariable.back().namedVariable.erase("__forin_src");
                        compiler->stackNamedVariable.back().namedVariable.erase("__forin_idx");
                    };
                    // get()'s return names the element (checked once, at the header). An `alias` result that
                    // is not itself the pointer is the address of the live element.
                    auto bindCallResult = [&]() {
                        const auto getRet = compiler->lastCallReturnType;
                        llvm::Value* result = elemVal;
                        if (result == nullptr) return;
                        // So is a C++ `T*&` result: it hands out the pointer's own slot.
                        if ((getRet.IsAlias && !getRet.Pointer) || getRet.IsCxxRefToPointer)
                            bindElement(result, nullptr);
                        else
                            bindElement(nullptr, result);
                        compiler->lastCallReturnType = getRet;
                    };
                    const auto iterationTempMark = compiler->MarkOwnedTemps();
                    // A 2-D row loop variable (`int[] r in m`) is a view of the row: its own slot
                    // takes the row's first element and the row's extent as its count.
                    const bool rowViewLoop = isFixedArray && elemType.IsArrayView
                        && collNV.TypeAndValue.Rare.get().ConstInnerDimensions.size() == 1;
                    if (rowViewLoop)
                    {
                        auto* arrTy = llvm::cast<llvm::ArrayType>(collNV.BaseType);
                        llvm::Value* zero   = compiler->builder->getInt64(0);
                        llvm::Value* idxI64 = compiler->builder->CreateZExt(
                            compiler->CreateLoad(indexAlloca), compiler->builder->getInt64Ty(), "idxi64");
                        auto* rowPtr = compiler->builder->CreateGEP(
                            arrTy, collNV.Storage, {zero, idxI64}, "rowptr");
                        auto* rowStart = compiler->builder->CreateGEP(
                            arrTy->getElementType(), rowPtr, {zero, zero}, "rowview");
                        auto& rowSlot = compiler->GetOrCreateStackVariable(varName);
                        compiler->builder->CreateStore(rowStart, rowSlot.Storage);
                        compiler->StoreRawArrayLength(rowSlot,
                            compiler->builder->getInt64(collNV.TypeAndValue.Rare.get().ConstInnerDimensions.front()));
                        compiler->SetRawArrayLengthStateForStorage(rowSlot.Storage,
                            LLVMBackend::RawArrayLengthState{ true, true, {} });
                    }
                    else if (isFixedArray)
                    {
                        auto* arrTy = llvm::cast<llvm::ArrayType>(collNV.BaseType);
                        llvm::Value* zero   = compiler->builder->getInt64(0);
                        llvm::Value* idxI64 = compiler->builder->CreateZExt(
                            compiler->CreateLoad(indexAlloca), compiler->builder->getInt64Ty(), "idxi64");
                        auto* elemPtr = compiler->builder->CreateGEP(
                            arrTy, collNV.Storage, {zero, idxI64}, "arrayelemptr");
                        elemStorage = elemPtr;
                        elemVal = compiler->builder->CreateLoad(arrTy->getElementType(), elemPtr, "arrayelem");
                        // Bind the loop variable as a BORROW - its alloca is hoisted and destructed
                        // once, so an owning bit-copy double-frees; matches the container `get`.
                        elemVal = compiler->ClearStringOwnedBit(elemVal);
                        elemVal = compiler->ClearStructOwnedBits(elemVal, elemType.TypeName);
                    }
                    else if (isArrayView)
                    {
                        // The element is the COLLECTION's (a `T*[]` view yields `T*` whatever the loop
                        // variable spells), so the element pointer depth comes from the view.
                        auto viewElemType = readTV;
                        const int viewElemDepth = collNV.TypeAndValue.ElementPointerDepth();
                        viewElemType.Pointer = viewElemDepth > 0;
                        viewElemType.ElemPointer = viewElemDepth >= 2;
                        viewElemType.PointerDepth = viewElemDepth >= 3 ? viewElemDepth : 0;
                        viewElemType.IsArrayView = false;
                        viewElemType.ConstArraySize = 0;
                        auto* viewElemLLVMType = compiler->GetType(viewElemType);
                        auto* viewValue = compiler->builder->CreateLoad(
                            compiler->GetType(collNV.TypeAndValue), collNV.Storage, "viewbase");
                        rangeCollectionValue = viewValue;
                        auto* idxI64 = compiler->builder->CreateZExt(
                            compiler->CreateLoad(indexAlloca), compiler->builder->getInt64Ty(), "idxi64");
                        elemStorage = compiler->builder->CreateGEP(
                            viewElemLLVMType, viewValue, idxI64, "viewelemptr");
                        elemVal = compiler->builder->CreateLoad(
                            viewElemLLVMType, elemStorage, "viewelem");
                        elemVal = compiler->ClearStringOwnedBit(elemVal);
                        elemVal = compiler->ClearStructOwnedBits(elemVal, elemType.TypeName);
                    }
                    else if (dataFieldIndex >= 0)
                    {
                        auto data = compiler->GetDataStructure(collNV.TypeAndValue.TypeName);
                        const auto& dataField = data.StructFields[(size_t)dataFieldIndex];
                        rangeHeaderStorage = headerThroughPointer ? collNV.Primary : collNV.Storage;
                        auto* dataSlot = compiler->CreateStructGEP(
                            headerStructType, rangeHeaderStorage, (uint32_t)dataFieldIndex);
                        auto* dataPtr = compiler->builder->CreateLoad(
                            compiler->GetType(dataField), dataSlot, "rangeptr");
                        auto* idxI64 = compiler->builder->CreateZExt(
                            compiler->CreateLoad(indexAlloca), compiler->builder->getInt64Ty(), "idxi64");
                        bindElement(compiler->builder->CreateGEP(
                            compiler->GetType(element.type), dataPtr, idxI64, "rangeelemslot"), nullptr);
                    }
                    else if (declaredElement)
                        declareElement();
                    else
                    {
                        elemVal = emitUserGet(indexNV);
                        bindCallResult();
                    }

                    // A converting copy has no live slot: the else branch assigns it to the loop variable.
                    if (convertedCopy)
                        elemStorage = nullptr;
                    auto& rangeVariable = compiler->GetOrCreateStackVariable(varName);
                    if (declaredElement) {}
                    else if (elemStorage != nullptr)
                    {
                        // Keep reads and writes of the loop variable on the live element slot. The
                        // fallback alloca is only needed for accessor legs that return a value.
                        rangeVariable.Storage = elemStorage;
                        rangeVariable.Primary = nullptr;
                        rangeVariable.BaseType = compiler->GetType(elemType);
                        if (elemType.IsAlias)
                        {
                            rangeVariable.IsAliasBorrow = true;
                            rangeVariable.IsOwning = false;
                        }
                    }
                    else if (elemVal)
                    {
                        // A converting copy reads the slot's signedness, as `T v = elem;` does.
                        compiler->CreateAssignment(elemVal, elemAlloca, sourceUnsigned, nullptr,
                            elemType.IsUnsignedInteger() != -1);
                    }

                    RangeForContext rangeCtx;
                    rangeCtx.variableName = varName;
                    // A declared element is an ordinary local, unless set() takes its assignments as before.
                    rangeCtx.localElement = declaredElement && !(isFaceType
                        ? compiler->HasInterfaceMethod(collNV.TypeAndValue.TypeName, "set")
                        : compiler->TypeHasMember(collNV.TypeAndValue.TypeName, "set"));
                    rangeCtx.collection = collNV;
                    rangeCtx.indexStorage = indexAlloca;
                    rangeCtx.collectionStorage = collNV.Storage;
                    rangeCtx.collectionValue = rangeCollectionValue;
                    rangeCtx.elementStorage = elemStorage;
                    rangeCtx.elementBaseType = compiler->GetType(elemType);
                    rangeCtx.elementType = elemType;
                    rangeCtx.elementDeclaredUnique = HasSoftDeclarationSpecifier(declSpecCtx, "unique");
                    if (isFixedArray)
                    {
                        rangeCtx.elementOwnershipKnown = true;
                        rangeCtx.elementOwnedByCollection = collNV.TypeAndValue.IsUnique
                            || compiler->IsCoreUniqueType(collNV.TypeAndValue.TypeName);
                    }
                    else if (isDirectContainer && !isFaceType && !isArrayView)
                    {
                        const std::string elementArg = MangledGenericArgument(*compiler,
                            collNV.TypeAndValue.TypeName, 0);
                        rangeCtx.elementOwnershipKnown = !elementArg.empty();
                        rangeCtx.elementOwnedByCollection = compiler->IsCoreUniqueType(elementArg);
                    }
                    rangeCtx.interfaceStorage = ifacePtr;
                    rangeCtx.isFixedArray = isFixedArray;
                    rangeCtx.isArrayView = isArrayView;
                    rangeCtx.isRowView = rowViewLoop;
                    rangeCtx.isInterface = isFaceType;
                    if (dataFieldIndex >= 0 && sizeFieldIndex >= 0)
                    {
                        rangeCtx.headerDataField = dataFieldIndex;
                        rangeCtx.headerSizeField = sizeFieldIndex;
                        rangeCtx.headerStorage = rangeHeaderStorage;
                        rangeCtx.headerType = headerStructType;
                        if (elemVal != nullptr && elemVal->getType()->isPointerTy())
                            rangeCtx.elementValue = elemVal;
                    }
                    rangeForStack_.push_back(std::move(rangeCtx));
                    compiler->RecordMoveGenBind(varName); // element is a fresh binding each iteration
                    // The iteration's frame: a declared element made its own; else the binding's temps (a
                    // closure the element reads) live in one until the iteration is left.
                    if (!declaredElement)
                    {
                        compiler->InitializeBlock(nullptr, true);
                        compiler->HoldOwnedTempsSince(iterationTempMark, compiler->stackNamedVariable.size() - 1);
                    }
                    PrepareLoopConditionalDropFlags(bodyStmt);
                    ParseControlledBody(bodyStmt);
                    rangeForStack_.pop_back();
                    compiler->CreateBlockBreak(nullptr, true);
                    compiler->CreateContinueCall();

                    // Increment block: i++
                    compiler->InitializeBlock(blockIncrement, false);
                    compiler->CreateIncrement(indexAlloca, 1);
                    compiler->CreateBlockBreak(blockCond, false);

                    // Resume
                    compiler->InitializeBlock(blockResume, false);
                    compiler->CreateBlockBreak(nullptr, true);
                    compiler->CreateBlockBreak(nullptr, true);

                    return;
                }
            }
        }
        else if (selectionStatement)
        {
            /*
            selectionStatement
                : 'if' '(' expression ')' statement ('else' statement)?
                | 'if' 'const' '(' expression ')' statement ('else' statement)?
                | 'switch' '(' expression ')' statement
                ;
            */

            if (selectionStatement->If() && selectionStatement->Const())
            {
                // if const (...) - compile-time conditional
                auto expression = selectionStatement->expression();
                auto innerStatement = selectionStatement->statement();

                int decision = DecideIfConstCondition(expression);
                if (decision < 0)
                {
                    LogErrorContext(selectionStatement, "'if const' condition must be a compile-time constant expression");
                    return;
                }

                bool taken = decision != 0;
                if (ifConstWithSkippedUses_.count(selectionStatement) != 0 && (taken || innerStatement.size() > 1))
                    QueueTakenArmUses(innerStatement[taken ? 0 : 1]);
                antlr4::tree::ParseTree* discardedArm = taken
                    ? (innerStatement.size() > 1 ? innerStatement[1] : nullptr) : innerStatement[0];
                if (taken)
                    ParseStatement(innerStatement[0]);
                else if (innerStatement.size() > 1)
                    ParseStatement(innerStatement[1]);
                CheckDiscardedArmJumps(compiler, discardedArm,
                    compiler->HasJumpTargetInCurrentFunction(true),
                    compiler->HasJumpTargetInCurrentFunction(false));
                return;
            }
            else if (selectionStatement->If())
            {
                auto expression = selectionStatement->expression();
                auto innerStatement = selectionStatement->statement();

                // Parse condition value before CreateBlock
                auto blockCondition = compiler->CreateBasicBlock("ifCondition");
                auto blockTrue = compiler->CreateBasicBlock("ifTrue");
                auto blockResume = compiler->CreateBasicBlock("ifResume");
                llvm::BasicBlock* blockElse = selectionStatement->Else() == nullptr ? nullptr : compiler->CreateBasicBlock("ifFalse");
                auto blockFalse = blockElse ? blockElse : blockResume;

                compiler->CreateBlockBreak(blockCondition, false);

                compiler->InitializeBlock(blockCondition, true, nullptr, nullptr, blockFalse);
                auto condition = ParseConditionExpression(expression);
                // A condition that folds (`Z != 0` with a const Z) leaves one arm dead: no refusal there.
                const auto ifFold = FoldGuardCondition(compiler, expression);
                condition = compiler->CoerceToBoolCondition(condition, true, expression);
                // Free owned-string temps produced inside the condition (e.g. `if (s.toString()
                // == x)`) here, while still in the condition block. The block-item flush runs in
                // the post-if merge block, where the dominance guard would drop them and leak.
                compiler->FlushOwnedTemps();
                compiler->FlushIndirectNullSets(); // a condition / for-clause ends its consumes here
                compiler->CreateConditionJump(condition, blockTrue, blockFalse);

                auto preIfMovedState = compiler->SaveMovedState();
                auto preIfOwnFlagState = compiler->SaveOwnFlagJoinState();

                // Only a `return` branch's moves truly vanish (the path exits the function). A
                // break/continue branch REJOINS later code (post-loop / next iteration), so its
                // moves must survive as maybe-moved - keep merging those. Track "this branch
                // returned" via straightLineReturned_ (set by the return handler), which is immune
                // to dead code after a return that would hide the ret terminator from a block check.
                bool enclosingReturned = straightLineReturned_;
                bool enclosingJumped = straightLineJumped_;
                bool enclosingContinued = straightLineContinued_;

                compiler->InitializeBlock(blockTrue, false);
                straightLineReturned_ = false;
                straightLineJumped_ = false;
                straightLineContinued_ = false;
                const size_t factDepth = cxxFactRegions_.contains(compiler->currentFunction)
                    ? cxxFactRegions_[compiler->currentFunction].size() : 0;
                lastPoppedCxxFactRegion_.Function = nullptr;
                {
                    LLVMBackend::ConstantDeadArmScope deadArm(compiler, ifFold && *ifFold == 0);
                    ParseControlledBody(innerStatement[0]);
                }
                CxxFactGroup thenFacts;
                const bool haveThenFacts = TakeCxxFactBranch(thenFacts, factDepth);
                bool thenReturned = straightLineReturned_ || straightLineJumped_;
                bool thenJumped = straightLineJumped_;
                bool thenContinued = straightLineContinued_;
                auto thenMovedState = compiler->SaveMovedState();
                auto thenOwnFlagState = compiler->SaveOwnFlagJoinState();

                compiler->CreateBlockBreak(blockResume, true);

                bool elseReturned = false;
                bool elseContinued = false;
                if (blockElse != nullptr)
                {
                    // Restore pre-branch moved state so else doesn't inherit if-branch moves.
                    compiler->RestoreMovedState(preIfMovedState);
                    compiler->RestoreOwnFlagJoinState(preIfOwnFlagState);

                    // else statement
                    compiler->InitializeBlock(blockElse, true);
                    straightLineReturned_ = false;
                    straightLineJumped_ = false;
                    straightLineContinued_ = false;
                    lastPoppedCxxFactRegion_.Function = nullptr;
                    {
                        LLVMBackend::ConstantDeadArmScope deadArm(compiler, ifFold && *ifFold != 0);
                        ParseControlledBody(innerStatement[1]);
                    }
                    CxxFactGroup elseFacts;
                    if (haveThenFacts && TakeCxxFactBranch(elseFacts, factDepth))
                        JoinCxxFactKills({ thenFacts, elseFacts }, thenFacts.Start);
                    elseReturned = straightLineReturned_ || straightLineJumped_;
                    elseContinued = straightLineContinued_;
                    auto elseMovedState = compiler->SaveMovedState();
                    auto elseOwnFlagState = compiler->SaveOwnFlagJoinState();
                    compiler->CreateBlockBreak(blockResume, true);

                    // Drop an EXITING branch's moves (return/break/continue never reach resume).
                    // A break/continue path's moves are re-merged at loop exit, so they are not
                    // lost. If both fall through, a var is moved if moved in either.
                    if (thenReturned && !elseReturned)
                        compiler->RestoreMovedState(elseMovedState);
                    else if (!thenReturned && elseReturned)
                        compiler->RestoreMovedState(thenMovedState);
                    else if (thenReturned && elseReturned)
                        compiler->RestoreMovedState(preIfMovedState);
                    else
                        compiler->MergeMovedStates(thenMovedState, elseMovedState);

                    if (thenReturned && !elseReturned)
                        compiler->RestoreOwnFlagJoinState(compiler->NormalizeOwnFlagJoinState(
                            elseOwnFlagState, compiler->IsInsideOwnershipControlFrame(
                                LLVMBackend::OwnFlagLoopFrame)));
                    else if (!thenReturned && elseReturned)
                        compiler->RestoreOwnFlagJoinState(compiler->NormalizeOwnFlagJoinState(
                            thenOwnFlagState, compiler->IsInsideOwnershipControlFrame(
                                LLVMBackend::OwnFlagLoopFrame)));
                    else if (thenReturned && elseReturned)
                        compiler->RestoreOwnFlagJoinState(preIfOwnFlagState);
                    else
                    {
                        auto mergedOwnFlagState = compiler->MergeOwnFlagJoinStates(
                            thenOwnFlagState, elseOwnFlagState,
                            compiler->IsInsideOwnershipControlFrame(LLVMBackend::OwnFlagLoopFrame));
                        compiler->RestoreOwnFlagJoinState(mergedOwnFlagState);
                    }
                }
                else if (thenReturned)
                {
                    // No else: the resume path is the condition-false path, which never ran the
                    // then-branch, so an exiting (return/break/continue) then-branch contributes
                    // no moves here. A break/continue's moves rejoin at loop exit instead.
                    compiler->RestoreMovedState(preIfMovedState);
                    if (thenJumped && (thenContinued
                        || (compiler->RetainLoopBreakBorrowState()
                            && !(compiler->RetainCurrentLoopBreakBorrowState()
                                && IsFirstIterationBreakCondition(compiler, selectionStatement)))))
                    {
                        // Preserve loop re-anchoring from break/continue paths. The branch does
                        // not reach this merge, but it can skip a later re-own on another iteration.
                        auto mergedOwnFlagState = compiler->MergeOwnFlagJoinStates(
                            thenOwnFlagState, preIfOwnFlagState,
                            compiler->IsInsideOwnershipControlFrame(LLVMBackend::OwnFlagLoopFrame));
                        compiler->RestoreOwnFlagJoinState(mergedOwnFlagState);
                    }
                    else compiler->RestoreOwnFlagJoinState(preIfOwnFlagState);
                }
                else
                {
                    // No else and the then-branch falls through: resume is reached from the then-branch
                    // AND the condition-false path (pre-if state). A re-init in only the then-branch
                    // must not revive the field for the false path, so merge the two (maybe-moved).
                    compiler->MergeMovedStates(thenMovedState, preIfMovedState);
                    auto mergedOwnFlagState = compiler->MergeOwnFlagJoinStates(
                        thenOwnFlagState, preIfOwnFlagState,
                        compiler->IsInsideOwnershipControlFrame(LLVMBackend::OwnFlagLoopFrame));
                    compiler->RestoreOwnFlagJoinState(mergedOwnFlagState);
                }

                // The enclosing straight-line has unconditionally returned iff it already had, or
                // this if returns on every path (both branches return; a no-else if falls through).
                straightLineReturned_ = enclosingReturned
                    || (blockElse != nullptr && thenReturned && elseReturned);
                straightLineJumped_ = enclosingJumped
                    || (blockElse != nullptr && thenReturned && elseReturned);
                straightLineContinued_ = enclosingContinued
                    || (blockElse != nullptr && thenReturned && elseReturned
                        && thenContinued && elseContinued);

                // resume
                compiler->InitializeBlock(blockResume, false);
                return;
            }
            else if (selectionStatement->Switch())
            {
                // Conservatively treat a switch as falling through (a return in one case must not
                // mark the enclosing straight-line as returned); restore the flag after the body.
                ReturnFlagGuard returnFlagGuard(&straightLineReturned_);
                // An arm's own `break` ends the arm, not the branch the switch sits in.
                ReturnFlagGuard jumpFlagGuard(&straightLineJumped_);
                ReturnFlagGuard continueFlagGuard(&straightLineContinued_);
                auto expression = selectionStatement->expression();
                auto body = selectionStatement->statement(0)->compoundStatement();

                SwitchContext switchCtx;
                switchCtx.resumeBlock = compiler->CreateBasicBlock("switchResume");

                // Pre-scan: collect all case/default labels and create their blocks
                if (body && body->blockItemList())
                {
                    for (auto blockItem : body->blockItemList()->blockItem())
                    {
                        auto stmt = blockItem->statement();
                        if (stmt) CollectCasesFromStatement(stmt, switchCtx);
                    }
                }

                // caseMap is keyed by parser-context pointers; sort by source position so
                // unordered-map bucket order cannot affect the generated IR.
                std::vector<CFlatParser::LabeledStatementContext*> orderedCaseLabels;
                orderedCaseLabels.reserve(switchCtx.caseMap.size());
                for (const auto& caseEntry : switchCtx.caseMap)
                    orderedCaseLabels.push_back(caseEntry.first);
                std::sort(orderedCaseLabels.begin(), orderedCaseLabels.end(),
                    [](auto* lhs, auto* rhs) {
                        return lhs->getStart()->getStartIndex() < rhs->getStart()->getStartIndex();
                    });

                auto switchDefault = switchCtx.defaultBlock ? switchCtx.defaultBlock : switchCtx.resumeBlock;

                // Owned-string temporaries produced while evaluating the scrutinee (the scrutinee
                // result of `switch (s.toString())`, plus any borrowed operands of a `switch (a + b)`
                // concat) are temporaries nothing else frees. They cannot be flushed before the
                // dispatch - the string-switch strcmp chain reads the scrutinee's buffer - and
                // matched cases branch away before any common post-dispatch point. So collect every
                // temp registered during scrutinee evaluation, pull them off the pending list (the
                // merge-block flush would otherwise drop them via the dominance guard and leak), and
                // re-register them at resumeBlock below, where every case/default path converges.
                // (A `return` inside a case leaks on that path - the same documented across-branch
                // temp limitation that applies elsewhere.)
                size_t pendingBefore = compiler->pendingOwnedStringTemps.size();
                const auto scrutineeTempMark = compiler->MarkOwnedTemps();
                // Same evaluation ParseExpression performs, but keeping the operand's signedness:
                // case labels are converted into the operand's type and that needs its signedness.
                llvm::Value* condVal = nullptr;
                bool condIsUnsigned = false;
                auto* condAssignCtx = expression->assignmentExpression();
                if (condAssignCtx != nullptr && condAssignCtx->conditionalExpression() != nullptr)
                {
                    auto condTyped = ParseConditionalExpression(condAssignCtx->conditionalExpression());
                    condVal = condTyped.value;
                    condIsUnsigned = condTyped.isUnsigned;
                    if (condTyped.hasSourceType)
                    {
                        switchCtx.condType = condTyped.sourceType;
                        switchCtx.hasCondType = true;
                    }
                    ProcessPlusPlus();
                }
                else if (switchCtx.isStringSwitch && condAssignCtx != nullptr)
                {
                    auto condNamed = ParseAssignmentExpressionNamed(condAssignCtx);
                    condVal = condNamed.Primary;
                    switchCtx.condType = condNamed.TypeAndValue;
                    switchCtx.hasCondType = true;
                    condIsUnsigned = condNamed.TypeAndValue.IsUnsignedInteger() == 1;
                    ProcessPlusPlus();
                    EnsureOperatorBoolForValue(condVal);
                }
                else
                {
                    condVal = ParseExpression(expression);
                }
                // An interface held behind a pointer (`IV[2] z`, `&x`, an `IV[]` view) is loaded once here,
                // so the subject is the fat value the dispatch and the arms read.
                if (switchCtx.isTypeSwitch && condVal != nullptr && condVal->getType()->isPointerTy()
                    && switchCtx.hasCondType
                    && (switchCtx.condType.IsInterface || switchCtx.condType.IsInterfacePointer))
                    condVal = compiler->builder->CreateLoad(compiler->GetFatPtrType(), condVal);
                switchCtx.condValue = condVal;

                std::vector<llvm::Value*> scrutineeTemps;
                for (size_t t = pendingBefore; t < compiler->pendingOwnedStringTemps.size(); t++)
                    scrutineeTemps.push_back(compiler->pendingOwnedStringTemps[t].first);
                compiler->pendingOwnedStringTemps.resize(pendingBefore);
                // A bare owned-call scrutinee (`switch (call())`) is not registered by any operator
                // site, so add condVal explicitly when it is an owned string temp not already collected.
                auto* condStrTy = llvm::StructType::getTypeByName(*compiler->context, "string");
                if (compiler->lastCallReturnsOwned && condVal && condStrTy != nullptr
                    && condVal->getType() == condStrTy
                    && std::find(scrutineeTemps.begin(), scrutineeTemps.end(), condVal) == scrutineeTemps.end())
                    scrutineeTemps.push_back(condVal);
                compiler->lastCallReturnsOwned = false;
                /*
                 * An unadopted `move IFace` type-switch scrutinee is bound as a hidden local of a scope
                 * around the switch, so every exit (end, break, no match, return, continue) frees it once.
                 */
                bool ifaceScrutineeScope = false;
                if (switchCtx.isTypeSwitch && compiler->IsOwningInterfaceTempValue(condVal))
                {
                    LLVMBackend::TypeAndValue scrutineeType;
                    scrutineeType.TypeName = compiler->FindOwnedReturnEntry(condVal)->TypeName;
                    scrutineeType.IsInterface = true;
                    scrutineeType.VariableName = "__cflat_switch_scrutinee";
                    compiler->SuppressCallerRelease(condVal);
                    compiler->InitializeBlock(nullptr, true);
                    auto* slot = compiler->CreateAlloca(compiler->GetFatPtrType());
                    compiler->builder->CreateStore(condVal, slot);
                    auto& scrutineeVariable = compiler->GetOrCreateStackVariable(scrutineeType.VariableName);
                    scrutineeVariable.Storage = slot;
                    scrutineeVariable.Primary = nullptr;
                    scrutineeVariable.BaseType = compiler->GetFatPtrType();
                    scrutineeVariable.TypeAndValue = scrutineeType;
                    scrutineeVariable.IsOwning = true;
                    scrutineeVariable.OwnsInterfaceBox = true;
                    compiler->RecordMoveGenBind(scrutineeType.VariableName);
                    auto* bindSlot = compiler->CreateAlloca(compiler->builder->getPtrTy());
                    compiler->builder->CreateStore(
                        compiler->builder->CreateExtractValue(condVal, { 1u }, "scrutinee_data"), bindSlot);
                    scrutineeVariable.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::InterfaceReleaseGuardSlot, bindSlot);
                    switchCtx.scrutineeBindSlot = bindSlot;
                    ifaceScrutineeScope = true;
                }
                // A named owning local scrutinee is a load of its storage; its scope exit frees
                // that box, so an escaping arm must null the storage's data field.
                if (switchCtx.isTypeSwitch && !ifaceScrutineeScope)
                    if (auto* scrutLoad = llvm::dyn_cast<llvm::LoadInst>(condVal))
                        if (const auto* owner = compiler->FindVariableByStorage(scrutLoad->getPointerOperand());
                            owner != nullptr && compiler->IsOwningInterfaceValue(*owner))
                            switchCtx.scrutineeNamedSlot = scrutLoad->getPointerOperand();

                // The scrutinee is a full-expression ([stmt.switch]): its other temps (`switch
                // (mk().tag)`) die before dispatch. A string compare chain reads it, so it flushes later.
                const auto afterScrutinee = compiler->MarkOwnedTemps();
                const bool scrutineeHasOtherTemps = afterScrutinee.Closures != scrutineeTempMark.Closures
                    || afterScrutinee.Structs != scrutineeTempMark.Structs
                    || afterScrutinee.Ptrs != scrutineeTempMark.Ptrs
                    || afterScrutinee.NewPtrs != scrutineeTempMark.NewPtrs;
                if (scrutineeHasOtherTemps && !switchCtx.isTypeSwitch && !switchCtx.isStringSwitch)
                    compiler->FlushOwnedTempsSince(scrutineeTempMark, nullptr);

                switchCtx.dispatchBlock = compiler->builder->GetInsertBlock();

                if (switchCtx.isTypeSwitch)
                {
                    // Type switch: dispatch on the concrete type behind an interface fat pointer
                    auto fatTy = compiler->GetFatPtrType();

                    // Validate: switch expression must be an interface-typed value (fat pointer)
                    // A raw or C++ pointer (or a ternary of pointers) is not an interface: refused here.
                    if (condVal->getType() != fatTy)
                        LogErrorContext(expression, "type switch expression must be interface-typed (fat pointer)");

                    // Extract dataPtr (field 1 of fat pointer)
                    llvm::Value* dataPtr = compiler->builder->CreateExtractValue(condVal, {1u});

                    // Load type descriptor from vtable[0]; a null interface matches no case (default arm).
                    llvm::Value* loadedDesc = LoadTypeDescFromInterface(condVal, expression, true);

                    // Emit linear dispatch chain: for each type case, check if it matches
                    for (auto* labeledCtx : orderedCaseLabels)
                    {
                        auto& entry = switchCtx.caseMap.at(labeledCtx);
                        if (!entry.isTypeCase) continue;  // skip non-type cases (shouldn't happen)

                        auto* nextCheck = compiler->CreateBasicBlock("typeswitch_next");

                        if (auto dsIt = compiler->dataStructures.find(entry.typeCaseName); dsIt != compiler->dataStructures.end())
                        {
                            // Concrete struct case: single type descriptor comparison
                            auto& sd = dsIt->second;
                            if (!sd.typeDescriptor)
                            {
                                LogErrorContext(expression, std::format("struct '{}' has no type descriptor",
                                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = entry.typeCaseName })));
                                continue;
                            }
                            auto* cmp = compiler->builder->CreateICmpEQ(loadedDesc, sd.typeDescriptor);
                            compiler->builder->CreateCondBr(cmp, entry.block, nextCheck);
                        }
                        else if (compiler->programTable.count(entry.typeCaseName))
                        {
                            // Concrete program case: single type descriptor comparison
                            auto& pd = compiler->programTable[entry.typeCaseName];
                            if (!pd.typeDescriptor)
                            {
                                LogErrorContext(expression, std::format("program '{}' has no type descriptor",
                                    SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = entry.typeCaseName })));
                                continue;
                            }
                            auto* cmp = compiler->builder->CreateICmpEQ(loadedDesc, pd.typeDescriptor);
                            compiler->builder->CreateCondBr(cmp, entry.block, nextCheck);
                        }
                        else if (compiler->HasInterface(entry.typeCaseName))
                        {
                            // Interface case: match if the concrete type implements this interface
                            compiler->builder->CreateCondBr(
                                compiler->TypeDescImplementsInterface(loadedDesc, entry.typeCaseName),
                                entry.block, nextCheck);
                        }
                        else
                        {
                            LogErrorContext(expression, std::format("'{}' is not a known struct or interface type",
                                SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = entry.typeCaseName })));
                        }

                        compiler->SwitchToBlock(nextCheck);
                    }
                    // Fall through to default case
                    compiler->CreateJump(switchDefault);
                }
                else if (switchCtx.isStringSwitch)
                {
                    const auto& sourceType = switchCtx.condType;
                    const std::string sourceTypeName = sourceType.TypeName.empty()
                        ? std::string() : compiler->ResolveTypeAlias(
                            compiler->ResolveQualifiedName(sourceType.TypeName));
                    auto* condLLVMType = condVal != nullptr ? condVal->getType() : nullptr;
                    const bool isStringValue = condStrTy != nullptr && condLLVMType == condStrTy;
                    const bool isCStringPointer = condLLVMType != nullptr
                        && condLLVMType->isPointerTy()
                        && ((sourceTypeName == "char"
                        && !sourceType.IsArrayView && sourceType.ValuePointerDepth() == 1
                        && sourceType.Pointer)
                            || compiler->JoinIsCharPointer(condVal, true));
                    auto literal = StringLiteralExpressionValue(condAssignCtx);
                    const bool isNarrowStringLiteral = literal.has_value()
                        && literal->IsNarrowOrUtf8 && !literal->HasExpressionSegment;
                    const bool isStringLiteralPointer = isNarrowStringLiteral
                        && condLLVMType != nullptr && condLLVMType->isPointerTy();
                    if (!isStringValue && !isCStringPointer && !isStringLiteralPointer)
                        LogErrorContext(expression,
                            "string case labels require a 'string' or 'char*' switch operand");

                    // A string operand (or a narrow literal, wrapped like any literal operand) compares
                    // with the same byte-exact, default-safe operator== that `s == "x"` calls.
                    llvm::Value* stringOperand = isStringValue ? condVal : nullptr;
                    if (stringOperand == nullptr && isStringLiteralPointer)
                        if (auto* c = llvm::dyn_cast<llvm::Constant>(condVal);
                            c != nullptr && compiler->IsStringLiteralConstant(c))
                            stringOperand = compiler->WrapStringLiteralAsString(condVal);
                    // A C string operand keeps C's strcmp over NUL-terminated bytes.
                    llvm::Function* strcmpFn = stringOperand == nullptr
                        ? compiler->GetOrDeclareStrcmp() : nullptr;
                    auto* i32Zero = compiler->builder->getInt32(0);

                    // Label bytes over the literal's tracked length, so "a" and "a\0" stay distinct.
                    auto literalBytes = [&](llvm::Constant* literal) -> std::optional<std::string> {
                        auto lenIt = compiler->stringLiteralLenByPtr.find(literal);
                        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(literal->stripPointerCasts());
                        if (lenIt == compiler->stringLiteralLenByPtr.end() || global == nullptr
                            || !global->hasInitializer() || lenIt->second < 0)
                            return std::nullopt;
                        auto* init = global->getInitializer();
                        if (llvm::isa<llvm::ConstantAggregateZero>(init))
                            return std::string((size_t)lenIt->second, '\0');
                        auto* data = llvm::dyn_cast<llvm::ConstantDataSequential>(init);
                        if (data == nullptr) return std::nullopt;
                        size_t bytes = (size_t)lenIt->second * data->getElementByteSize();
                        llvm::StringRef raw = data->getRawDataValues();
                        if (bytes > raw.size()) return std::nullopt;
                        return raw.substr(0, bytes).str();
                    };
                    std::set<std::string> seenStringLabels;
                    /*
                     * Scrutinee temps outlive the compare chain: every match (and the no-match edge)
                     * joins one block that flushes them once, then dispatches on the matched index.
                     */
                    llvm::BasicBlock* matchedBlock = scrutineeHasOtherTemps
                        ? compiler->CreateBasicBlock("switchStrMatched") : nullptr;
                    std::vector<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>> matchedEdges;

                    for (auto* labeledCtx : orderedCaseLabels)
                    {
                        auto& entry = switchCtx.caseMap.at(labeledCtx);
                        if (!entry.strLiteral) continue;
                        if (auto bytes = literalBytes(entry.strLiteral); bytes.has_value())
                        {
                            // A C string operand compares up to its first NUL, so its label key stops there too.
                            if (stringOperand == nullptr)
                                if (auto nul = bytes->find('\0'); nul != std::string::npos) bytes->resize(nul);
                            if (!seenStringLabels.insert(*bytes).second)
                                LogErrorContext(labeledCtx, std::format("duplicate case label '{}' in switch",
                                    labeledCtx->constantExpression()->getText()));
                        }
                        auto* nextBlock = compiler->CreateBasicBlock("switchCmp");
                        llvm::Value* isEqual = nullptr;
                        if (stringOperand != nullptr)
                        {
                            auto* label = compiler->WrapStringLiteralAsString(entry.strLiteral);
                            isEqual = TryBinaryOperatorOverload(stringOperand, "==", label, expression);
                            if (isEqual != nullptr && isEqual->getType() != compiler->builder->getInt1Ty())
                                isEqual = compiler->builder->CreateIsNotNull(isEqual);
                        }
                        else
                        {
                            auto* cmpResult = compiler->builder->CreateCall(strcmpFn, { condVal, entry.strLiteral });
                            isEqual = compiler->builder->CreateICmpEQ(cmpResult, i32Zero);
                        }
                        if (isEqual == nullptr)
                        {
                            LogErrorContext(labeledCtx, std::format(
                                "string switch could not compare label '{}' with a '{}' operand",
                                labeledCtx->constantExpression()->getText(), isStringValue ? "string" : "char*"));
                            isEqual = compiler->builder->getFalse();
                        }
                        if (matchedBlock != nullptr)
                        {
                            matchedEdges.emplace_back(compiler->builder->GetInsertBlock(), entry.block);
                            compiler->builder->CreateCondBr(isEqual, matchedBlock, nextBlock);
                        }
                        else
                            compiler->builder->CreateCondBr(isEqual, entry.block, nextBlock);
                        compiler->SwitchToBlock(nextBlock);
                    }
                    if (matchedBlock != nullptr)
                    {
                        matchedEdges.emplace_back(compiler->builder->GetInsertBlock(), switchDefault);
                        compiler->CreateJump(matchedBlock);
                        compiler->SwitchToBlock(matchedBlock);
                        auto* i32Ty = compiler->builder->getInt32Ty();
                        auto* matchedIndex = compiler->builder->CreatePHI(
                            i32Ty, (unsigned)matchedEdges.size(), "switchStrIndex");
                        for (size_t e = 0; e < matchedEdges.size(); ++e)
                            matchedIndex->addIncoming(llvm::ConstantInt::get(i32Ty, e), matchedEdges[e].first);
                        compiler->FlushOwnedTempsSince(scrutineeTempMark, nullptr);
                        auto* indexSwitch = compiler->builder->CreateSwitch(
                            matchedIndex, switchDefault, (unsigned)matchedEdges.size());
                        for (size_t e = 0; e + 1 < matchedEdges.size(); ++e)
                            indexSwitch->addCase(llvm::ConstantInt::get(i32Ty, e), matchedEdges[e].second);
                    }
                    else
                        compiler->CreateJump(switchDefault);
                }
                else
                {
                    auto switchInst = compiler->CreateSwitchInst(condVal, switchDefault, (unsigned)switchCtx.caseMap.size());
                    std::map<std::string, CFlatParser::LabeledStatementContext*> seenCaseValues;
                    for (auto* labeledCtx : orderedCaseLabels)
                    {
                        auto& entry = switchCtx.caseMap.at(labeledCtx);
                        if (!entry.value)  // null value = wildcard (_) arm, handled via defaultBlock
                            continue;
                        if (condVal->getType()->isIntegerTy())
                        {
                            auto wide = compiler->WidenCaseValue(entry.value, entry.valueIsUnsigned,
                                condVal->getType());
                            if (!compiler->CaseValueFits(wide, entry.valueIsUnsigned, condVal->getType(), condIsUnsigned))
                                LogErrorContext(labeledCtx, std::format(
                                    "case label '{}' does not fit the switch operand type '{}'",
                                    llvm::toString(wide, 10, true),
                                    LLVMBackend::SpellIntegerType(condVal->getType(), condIsUnsigned)));
                        }
                        auto* coerced = compiler->CoerceCaseValue(entry.value, condVal->getType(), entry.valueIsUnsigned);
                        // Two labels that convert to the same operand-typed constant would make an
                        // invalid SwitchInst, so diagnose them here instead of failing verification.
                        std::string key = llvm::toString(coerced->getValue(), 16, false);
                        if (seenCaseValues.count(key) > 0)
                            LogErrorContext(labeledCtx, std::format(
                                "duplicate case label '{}' in switch",
                                llvm::toString(coerced->getValue(), 10, !condIsUnsigned)));
                        seenCaseValues[key] = labeledCtx;
                        switchInst->addCase(coerced, entry.block);
                    }
                }

                // Push scope: break -> resumeBlock, no continue (propagates to outer loop)
                compiler->InitializeBlock(nullptr, true, nullptr, switchCtx.resumeBlock, nullptr);

                switchCtx.preSwitchMoved = compiler->SaveMovedState();
                switchCtx.preSwitchOwnFlag = compiler->SaveOwnFlagJoinState();
                switchCtx.loopDepth = loopBreakMovedStates_.size();
                switchStack.push_back(switchCtx);

                {
                    // One frame for the whole body: every statement of a case group is conditional on its label.
                    OwnershipControlScope switchBodyControlScope(compiler, LLVMBackend::OwnFlagSwitchFrame);
                    CxxFactRegionScope factCases(*this, false, true,
                                                 switchCtx.defaultBlock != nullptr);
                    if (body && body->blockItemList())
                        ParseBlockItemList(body->blockItemList());
                }

                for (const auto& local : switchStack.back().skippedLocalDefaults)
                    compiler->InitializeSkippedSwitchLocal(switchStack.back().dispatchBlock,
                        local.storage, local.rawArrayLengthStorage, local.ownFlag,
                        local.conditionalDropFlag);

                // Fallthrough at end of switch body -> resume
                const bool bodyFallsThrough = compiler->CurrentBlockCanFallThrough();
                if (compiler->IsInsertBlockLive() && !compiler->IsCurrentBlockUnreachable())
                    switchStack.back().exitOwnFlag.push_back(compiler->SaveOwnFlagJoinState());
                compiler->CreateBlockBreak(switchCtx.resumeBlock, true);

                // Resume is reached from every exit (break, arm end, last case fall-through) and,
                // without a default, from the dispatch itself (pre-switch state).
                auto exitMoved = std::move(switchStack.back().exitMoved);
                auto exitOwnFlag = std::move(switchStack.back().exitOwnFlag);
                auto scrutineeArmBinds = std::move(switchStack.back().scrutineeArmBinds);
                switchStack.pop_back();
                // Only paths that reach the end count: drop what a last arm that cannot left behind.
                if (!bodyFallsThrough)
                    compiler->RestoreMovedState(exitMoved.empty() ? switchCtx.preSwitchMoved : exitMoved.front());
                for (const auto& snap : exitMoved)
                    compiler->MergeMovedStateInto(snap);
                if (switchCtx.defaultBlock == nullptr)
                    compiler->MergeMovedStateInto(switchCtx.preSwitchMoved);

                if (switchCtx.defaultBlock == nullptr)
                    exitOwnFlag.push_back(switchCtx.preSwitchOwnFlag);
                if (!exitOwnFlag.empty())
                {
                    auto mergedOwnFlagState = exitOwnFlag.front();
                    bool keepMayBeFalse = compiler->IsInsideOwnershipControlFrame(
                        LLVMBackend::OwnFlagLoopFrame);
                    for (size_t i = 1; i < exitOwnFlag.size(); ++i)
                        mergedOwnFlagState = compiler->MergeOwnFlagJoinStates(
                            mergedOwnFlagState, exitOwnFlag[i], keepMayBeFalse);
                    if (exitOwnFlag.size() == 1)
                        mergedOwnFlagState = compiler->NormalizeOwnFlagJoinState(
                            mergedOwnFlagState, keepMayBeFalse);
                    compiler->RestoreOwnFlagJoinState(mergedOwnFlagState);
                }

                compiler->InitializeBlock(switchCtx.resumeBlock, false);
                // Free the scrutinee temporaries now that the dispatch is done and all paths have
                // converged here. Registered against resumeBlock so the block-item flush (which runs
                // next, still positioned in resumeBlock) emits the destructors; each temp is computed
                // in the switch-entry block, which dominates resumeBlock.
                for (auto* t : scrutineeTemps)
                    compiler->RegisterOwnedStringTemp(t);
                // An arm whose binding is anything but a plain borrow (copied, captured, consumed,
                // returned, stored) hands the box to the user: null its owner (leak, not free).
                for (const auto& [data, bindStore] : scrutineeArmBinds)
                    compiler->NoteMoveIfaceDowncast(data);
                for (const auto& [data, bindStore] : scrutineeArmBinds)
                    if (compiler->TypeCaseBindingMayEscape(data))
                    {
                        if (switchCtx.scrutineeNamedSlot != nullptr)
                            // Named owner: null it right before the consuming instruction, not on entry.
                            compiler->NullOwnerAtConsumption(data, llvm::cast<llvm::StoreInst>(bindStore),
                                switchCtx.scrutineeNamedSlot);
                        else
                        {
                            llvm::IRBuilder<> at(bindStore->getParent(), std::next(bindStore->getIterator()));
                            at.CreateStore(llvm::ConstantPointerNull::get(at.getPtrTy()), switchCtx.scrutineeBindSlot);
                        }
                    }
                if (ifaceScrutineeScope)
                    compiler->CreateBlockBreak(nullptr, true);
                return;
            }
        }
        else if (compoundStatement)
        {
            compiler->InitializeBlock(nullptr, true);
            auto blockList = compoundStatement->blockItemList();
            if (blockList)
                ParseBlockItemList(blockList);
            compiler->CreateBlockBreak(nullptr, true);
            return;
        }
        else if (expectErrorStmt)
        {
            std::string rawText = expectErrorStmt->StringLiteral()->getText();

            if (auto* cs = expectErrorStmt->compoundStatement())
            {
                // Scoped block form: expect_error("msg") { ... } - error must occur inside the braces.
                size_t expectScope = compilerLLVM->ArmExpectScope(ProcessRawText(rawText, expectErrorStmt), SIZE_MAX);
                size_t savedDepth = compilerLLVM->stackNamedVariable.size();
                auto* entryBB = compilerLLVM->builder->GetInsertBlock();
                bool entryWasUnterminated = entryBB != nullptr && cflat_llvm::GetTerminatorOrNull(entryBB) == nullptr;
                auto ownedTempMark = compiler->MarkOwnedTemps();
                // Rewind point for the per-function pending logs (see PendingAnalysisMark).
                auto* markedFn = entryBB != nullptr ? entryBB->getParent() : nullptr;
                auto pendingMark = compilerLLVM->MarkPendingAnalyses(markedFn);
                auto pendingInstantiationMark = MarkPendingInstantiations();
                auto recoveryMark = MarkExpectErrorRecoveryState();
                compiler->InitializeBlock(nullptr, true);
                bool errorReceived = false;
                // LAMRET: a probe re-runs as the real emission, so only that one prints the match.
                llvm::SaveAndRestore<bool> quietInProbe(compilerLLVM->quietExpectedError_,
                    lambdaReturnProbe_ != nullptr
                        && lambdaReturnProbe_->OwnedSet.contains(compiler->currentFunction));
                try
                {
                    if (auto* blockList = cs->blockItemList())
                        ParseBlockItemList(blockList);
                    // A sink in a loop inside this block is decided here when no back edge can change it.
                    compilerLLVM->ResolveProvenBorrowSinks(true);
                }
                catch (const ExpectedErrorReceived&)
                {
                    size_t caughtExpectScope = compilerLLVM->activeExpectScope_;
                    errorReceived = caughtExpectScope == expectScope;
                    RestoreExpectErrorRecoveryState(recoveryMark, markedFn);
                    // The rest of the block never ran (see the file-scope catch). Today the grammar
                    // puts no classDefinition in a function body, so this is a defensive no-op.
                    ForgetIfConstGuardedImpls(compilerLLVM, cs);
                    // Pop any extra nested frames without destructors (error path).
                    while (compilerLLVM->stackNamedVariable.size() > savedDepth)
                    {
                        compilerLLVM->RestoreScopedOwnedRebinds(compilerLLVM->stackNamedVariable.back());
                        compilerLLVM->stackNamedVariable.pop_back();
                    }
                    // The swallowed diagnostic already answered everything this block queued;
                    // leaving it queued makes the end-of-module sweep report it a second time.
                    compilerLLVM->RewindPendingAnalyses(markedFn, pendingMark);
                    // Generic requests this block queued answer the swallowed error too; those
                    // queued before the block stay (they drain from their own flush).
                    DropPendingInstantiationsSince(pendingInstantiationMark);
                    compilerLLVM->DiscardOwnedTempsSince(ownedTempMark);
                    // Terminate abandoned blocks and reconnect the live path to recovery.
                    if (auto* bb = compilerLLVM->builder->GetInsertBlock())
                    {
                        auto* function = bb->getParent();
                        auto* resume = llvm::BasicBlock::Create(
                            *compilerLLVM->context, "after_expect_error", function);
                        if (!compiler->IsBlockTerminated())
                            compilerLLVM->builder->CreateUnreachable();
                        // A throwing diagnostic can unwind through a guarded expression whose
                        // sibling arm is not the current insert block (for example `?.`). The
                        // expectation harness continues compilation, so close every abandoned
                        // block in this function before creating its recovery continuation.
                        for (auto& abandoned : *function)
                        {
                            if (&abandoned == resume)
                                continue;
                            if (cflat_llvm::GetTerminatorOrNull(&abandoned) == nullptr)
                            {
                                compilerLLVM->builder->SetInsertPoint(&abandoned);
                                compilerLLVM->builder->CreateUnreachable();
                            }
                        }
                        if (entryWasUnterminated && entryBB->getParent() == function)
                        {
                            if (auto* terminator = cflat_llvm::GetTerminatorOrNull(entryBB))
                            {
                                // An unwind-cleanup invoke can end the entry block; its result
                                // feeds only the abandoned continuation.
                                if (!terminator->use_empty())
                                    terminator->replaceAllUsesWith(
                                        llvm::PoisonValue::get(terminator->getType()));
                                terminator->eraseFromParent();
                            }
                            compilerLLVM->builder->SetInsertPoint(entryBB);
                            compilerLLVM->builder->CreateBr(resume);
                            // The erased terminator may have been the body's branch into a join
                            // (a `move` argument's copy/merge). Entry no longer reaches those
                            // blocks, so their PHI edges from entry are stale for the verifier.
                            for (auto& abandoned : *function)
                            {
                                if (&abandoned == resume)
                                    continue;
                                for (auto& inst : abandoned)
                                    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(&inst))
                                        if (phi->getBasicBlockIndex(entryBB) >= 0)
                                            phi->removeIncomingValue(entryBB, false);
                            }
                        }
                        compilerLLVM->builder->SetInsertPoint(resume);
                        expectErrorRecoveryBlock_ = resume;
                    }
                    compilerLLVM->RestoreExpectScope(caughtExpectScope);
                }

                if (!errorReceived && compilerLLVM->quietExpectedError_)
                {
                    // Some errors need the real return type: only the real emission can give a verdict.
                    compiler->CreateBlockBreak(nullptr, true);
                    compilerLLVM->RestoreExpectScope(expectScope);
                }
                else if (!errorReceived)
                {
                    compiler->CreateBlockBreak(nullptr, true);
                    // A deferred #8 owned by this block decides it at module end.
                    if (!compilerLLVM->expectedError.empty() && !compilerLLVM->DeferExpectationVerdict())
                    {
                        std::cout << std::format("FAIL: expected error '{}' did not occur\n",
                                                  compilerLLVM->expectedError);
                        compilerLLVM->expectedError.clear();
                        if (compilerLLVM->diagnosticSink_)
                            throw CompilerAbortException{ "expected error did not occur", compilerLLVM->sourceFileName, 0, 0 };
                        else
                            compilerLLVM->FailCompilation("expected error did not occur");
                    }
                }
            }
            else
            {
                // Bare-semicolon form: expect_error("msg"); - error must occur before the enclosing scope exits.
                compilerLLVM->ArmExpectScope(ProcessRawText(rawText, expectErrorStmt), compilerLLVM->stackNamedVariable.size());
            }
            return;
        }

        else if (auto* lockStmt = statement->lockStatement())
        {
            // lock (expr1, expr2, ...) { body }
            // Acquire all mutexes in order, parse body, release in reverse order on scope exit.
            auto* lockClauseCtx = lockStmt->lockClause();
            auto lockArgs = lockClauseCtx->lockArgList()->expression();

            struct AcquiredLock
            {
                std::string canonical;
                std::string acquireMethod;
                std::string releaseMethod;
                std::string typeName;
                LockMode heldMode = LockMode::Exclusive;
                llvm::Value* mutexPtr = nullptr; // address release() is called on - the mutex itself
            };
            std::vector<AcquiredLock> acquired;

            for (auto* exprCtx : lockArgs)
            {
                // Determine mode: strip trailing .read/.write soft keyword.
                std::string mode = GetLockArgMode(exprCtx);
                std::string canonical = GetLockArgCanonical(exprCtx);

                // Evaluate the base expression (without .read/.write suffix).
                // For .read/.write, we need the base expression's assignmentExpression context.
                // Since getText() strips whitespace, we reconstruct the base by truncating.
                // The simplest approach: evaluate the full expression but intercept if mode set.
                LLVMBackend::NamedVariable mutexNV;
                if (mode.empty())
                {
                    mutexNV = ParseAssignmentExpressionNamed(exprCtx->assignmentExpression());
                }
                else
                {
                    // `rw.read` / `rw.write`: the mode suffix is a soft keyword, not a real field.
                    // Evaluate the postfix chain minus the trailing '.'/'read'/'write' children.
                    auto* pfx = tryGetPostfixExpression(exprCtx);
                    if (pfx == nullptr || pfx->children.size() < 3)
                    {
                        LogErrorContext(lockStmt, std::format(
                            "lock: '{}' mode requires a simple lock target, e.g. 'lock(rw.{})'.", mode, mode));
                        return;
                    }
                    mutexNV = ParsePostfixExpression(pfx, true, 2);
                }

                // Spill into alloca if returned by value (no storage pointer).
                if (mutexNV.Storage == nullptr && mutexNV.Primary != nullptr)
                {
                    llvm::Type* ty = mutexNV.BaseType ? mutexNV.BaseType : compiler->GetType(mutexNV.TypeAndValue);
                    auto* spill = compiler->CreateAlloca(ty);
                    compiler->CreateAssignment(mutexNV.Primary, spill);
                    mutexNV.Storage = spill;
                    mutexNV.Primary = nullptr;
                }

                if (!mutexNV.Storage)
                {
                    LogErrorContext(lockStmt, std::format("lock: expression '{}' must be a lock variable.", canonical));
                    return;
                }

                std::string mutexTypeName = mutexNV.TypeAndValue.TypeName;

                // A dynamically-dispatched lock cannot be named: the lock-set analysis
                // canonicalizes targets by name, so an interface-typed value is rejected.
                if (compiler->HasInterface(mutexTypeName))
                {
                    LogErrorContext(lockStmt, std::format(
                        "lock: '{}' is an interface value of type '{}'; lock() requires a concrete lock type.",
                        canonical, SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = mutexTypeName })));
                    return;
                }

                // Classify the receiver against the capability table. "write" and "" are both
                // the exclusive mode; "read" selects the shared row; "optimistic" demands
                // IOptimisticLockable, which is a checking capability with no scoped lowering.
                std::string wantMode = (mode == "read" || mode == "optimistic") ? mode : "";
                const char* wantIface = CapabilityForLockMode(wantMode);
                if (!compiler->TypeHasCapability(mutexTypeName, wantIface))
                {
                    if (wantMode.empty())
                        LogErrorContext(lockStmt, std::format(
                            "lock: type '{}' is not a lock type (missing [Capability(ILockable)]).",
                            SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = mutexTypeName })));
                    else
                        LogErrorContext(lockStmt, std::format(
                            "lock: type '{}' does not support '{}' mode (missing [Capability({})]).",
                            SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = mutexTypeName }), wantMode, wantIface));
                    return;
                }

                const CapabilitySpec* spec = nullptr;
                for (const auto& cap : kCapabilities)
                {
                    if (wantMode != cap.Mode) continue;
                    if (!compiler->TypeHasCapability(mutexTypeName, cap.Iface)) continue;
                    spec = &cap;
                    break;
                }
                if (spec == nullptr)
                {
                    // Only 'optimistic' reaches here: it validates, it does not acquire, so there
                    // is no acquire/release pair for a scoped block to bracket the body with.
                    LogErrorContext(lockStmt, std::format(
                        "lock: '{}' mode has no scoped form; call '{}.read(() => {{ ... }})' instead.",
                        wantMode, canonical));
                    return;
                }
                std::string acquireMethod = spec->Acquire;
                std::string releaseMethod = spec->Release;

                // For a pointer lock arg (mutex*), Storage is the address of the pointer field
                // (mutex**); releasing that would unlock the wrong address and leak the lock forever.
                llvm::Value* mutexPtr = mutexNV.Storage;
                if (mutexNV.TypeAndValue.Pointer)
                    mutexPtr = compiler->CreateLoad(compiler->builder->getPtrTy(), mutexNV.Storage);

                // Call acquire / acquire_read.
                LLVMBackend::NamedVariable selfArg = mutexNV;
                selfArg.TypeAndValue.VariableName = "";
                compiler->CreateOverloadedFunctionCall(acquireMethod, { selfArg });

                llvm::Function* unlockFn = FindMethodOf(releaseMethod, mutexTypeName);
                if (!unlockFn)
                {
                    LogErrorContext(lockStmt, std::format(
                        "lock: type '{}' has no '{}' method.",
                        SpellType(*compiler, LLVMBackend::TypeAndValue{ .TypeName = mutexTypeName }), releaseMethod));
                    return;
                }

                acquired.push_back({ canonical, acquireMethod, releaseMethod, mutexTypeName,
                                     LockModeFromSuffix(mode), mutexPtr });
            }

            // Push the lock scope and register a cleanup for every acquired mutex, so
            // scope exit releases all of them (in reverse) instead of only the first.
            compiler->InitializeBlock(nullptr, true);
            for (const auto& lk : acquired)
            {
                compiler->stackNamedVariable.back().lockCleanups.push_back(
                    LLVMBackend::StackState::LockCleanup{
                        .UnlockFn = FindMethodOf(lk.releaseMethod, lk.typeName),
                        .MutexPtr = lk.mutexPtr,
                    });
            }

            // Update lock-set for static analysis. Save each token's prior state so a nested
            // `lock (m.read)` inside an outer `lock (m)` restores the outer mode on exit
            // instead of dropping the lock from the set entirely.
            std::vector<std::pair<std::string, std::optional<LockMode>>> savedTokens;
            for (const auto& lk : acquired)
            {
                for (auto& tok : LockSetAliases(lk.canonical))
                {
                    auto it = currentLockSet.find(tok);
                    savedTokens.emplace_back(tok,
                        it == currentLockSet.end() ? std::optional<LockMode>{} : std::optional<LockMode>{ it->second });
                    currentLockSet[tok] = lk.heldMode;
                }
            }

            // Parse the body.
            auto* blockList = lockStmt->compoundStatement()->blockItemList();
            if (blockList)
                ParseBlockItemList(blockList);

            // Restore the lock-set.
            for (auto it = savedTokens.rbegin(); it != savedTokens.rend(); ++it)
            {
                if (it->second.has_value())
                    currentLockSet[it->first] = *it->second;
                else
                    currentLockSet.erase(it->first);
            }

            // Close the scope - EmitDestructorsForScope will call unlock().
            compiler->CreateBlockBreak(nullptr, true);
            return;
        }

        LogErrorContext(statement, "Unhandled statement type.");
        return;
    }

// Reads an earlier formal's bound value as the formal's own scalar type, as the call converts it
// (an int literal bound to a double, a narrower integer to a wider one, a char* to a 'string').
// Returns false when the bound value cannot be read as the formal without a call conversion.
bool MainListener::ConvertBoundDefaultFormal(LLVMBackend::NamedVariable& bound,
                                             const LLVMBackend::TypeAndValue& formal, bool sourceUnsigned)
{
    auto& compiler = *compilerLLVM;
    LLVMBackend::TypeAndValue valueFormal = formal;
    if (!valueFormal.Pointer) { valueFormal.IsAlias = false; valueFormal.IsRvalueRef = false; }
    llvm::Type* formalType = compiler.GetType(valueFormal);
    if (formalType == nullptr) return false;
    llvm::Value* value = bound.Primary;
    if (value == nullptr && bound.Storage != nullptr && bound.BaseType != nullptr
        && bound.BaseType != formalType
        && (bound.BaseType->isIntegerTy() || bound.BaseType->isFloatingPointTy()))
        value = compiler.CreateLoad(bound.BaseType, bound.Storage);
    if (value == nullptr) return bound.Storage != nullptr;
    llvm::Type* valueType = value->getType();
    if (valueType == formalType && (!valueFormal.IsFatInterfaceValue() || !bound.TypeAndValue.IsInterface
            || bound.TypeAndValue.TypeName == valueFormal.TypeName)) return true;
    auto& builder = *compiler.builder;
    if (formalType->isIntegerTy() && valueType->isIntegerTy())
        value = formalType->getIntegerBitWidth() == 1 ? compiler.CoerceToBoolCondition(value)
            : valueType->getIntegerBitWidth() > formalType->getIntegerBitWidth()
                ? builder.CreateTrunc(value, formalType)
                : compiler.Upconvert(value, formalType, sourceUnsigned);
    else if (formalType->isFloatingPointTy() && valueType->isIntegerTy())
        value = sourceUnsigned ? builder.CreateUIToFP(value, formalType)
                               : builder.CreateSIToFP(value, formalType);
    else if (formalType->isFloatingPointTy() && valueType->isFloatingPointTy())
        value = builder.CreateFPCast(value, formalType);
    else if (!valueFormal.Pointer && valueFormal.TypeName == "string" && valueType->isPointerTy()
             && !bound.TypeAndValue.IsFunctionPointer)
        value = compiler.CoerceCharPointerToString(value);   // a non-owning borrow, as a declaration
    else if (valueFormal.IsFatInterfaceValue())
        value = compiler.ViewAsInterface(value, bound.TypeAndValue, bound.Storage, valueFormal.TypeName);
    else
        return false;
    if (value == nullptr || value->getType() != formalType) return false;
    bound.Primary = value;
    bound.BaseType = value->getType();
    bound.Storage = nullptr;
    return true;
}

// The arms of `I p = c ? a() : b()` are owned and converted as those of a written argument are.
bool MainListener::IsInterfaceJoinDefault(const LLVMBackend::TypeAndValue& parameter,
                                          CFlatParser::AssignmentExpressionContext* expression)
{
    if (SoleTernaryExpression(expression) == nullptr) return false;
    if (parameter.IsFatInterfaceValue()) return true;
    return !parameter.Pointer && compilerLLVM->IsCoreUniqueType(parameter.TypeName)
        && compilerLLVM->IsInterfaceType(MangledGenericArgument(*compilerLLVM, parameter.TypeName));
}

// `I p = c ? new A() : new B()`: the join names no class, so it is boxed as a written argument's is.
void MainListener::BoxClassJoinDefault(LLVMBackend::NamedVariable& value, LLVMBackend::TypeAndValue parameter)
{
    if (!value.TypeAndValue.TypeName.empty()) return;
    if (!parameter.Pointer && compilerLLVM->IsCoreUniqueType(parameter.TypeName))
    {
        parameter.TypeName = MangledGenericArgument(*compilerLLVM, parameter.TypeName);
        parameter.IsInterface = compilerLLVM->IsInterfaceType(parameter.TypeName);
    }
    if (!parameter.IsFatInterfaceValue()) return;
    parameter.Pointer = false;   // set by `I?`, which is no pointer
    std::string interfaceName;
    llvm::Value* fat = BoxPointerJoinArgument({ &parameter }, value.Primary, interfaceName);
    if (fat == nullptr) return;
    value.Primary = fat;
    value.BaseType = fat->getType();
    value.TypeAndValue.TypeName = interfaceName;
    value.TypeAndValue.IsInterface = true;
    value.TypeAndValue.Pointer = false;
}

LLVMBackend::NamedVariable MainListener::EvaluateCFlatDefaultArgument(
        const std::string& functionName, size_t parameterIndex,
        const LLVMBackend::TypeAndValue& parameterType,
        std::vector<LLVMBackend::NamedVariable>& earlierArguments)
{
    auto* compiler = compilerLLVM;
    const auto activeKey = std::make_pair(functionName, parameterIndex);
    if (!compiler->activeCFlatDefaultArgumentEvaluations.insert(activeKey).second)
        return {};
    struct RestoreActiveDefaultEvaluation
    {
        std::set<std::pair<std::string, size_t>>& Active;
        std::pair<std::string, size_t> Key;
        ~RestoreActiveDefaultEvaluation() { Active.erase(Key); }
    } restoreActiveDefaultEvaluation{ compiler->activeCFlatDefaultArgumentEvaluations, activeKey };
    auto found = compiler->cflatDefaultArgumentContexts.find(functionName);
    if (found == compiler->cflatDefaultArgumentContexts.end()
        || parameterIndex >= found->second.size())
        return {};
    const auto& defaultContext = found->second[parameterIndex];
    auto* initializer = defaultContext.Initializer;
    if (initializer == nullptr)
        return {};
    // The default is a full expression: its postfix ++/-- land before the value reaches the call.
    FullExpressionPostfixScope defaultPostfix(this, ExpressionHasPostfixIncDec(initializer));

    auto savedStack = std::move(compiler->stackNamedVariable);
    compiler->stackNamedVariable.clear();
    struct RestoreDefaultLookupStack
    {
        std::vector<LLVMBackend::StackState>& Slot;
        std::vector<LLVMBackend::StackState> Saved;
        ~RestoreDefaultLookupStack() { Slot = std::move(Saved); }
    } restoreStack{ compiler->stackNamedVariable, std::move(savedStack) };
    struct RestoreExpectedType
    {
        LLVMBackend::TypeAndValue& Slot;
        LLVMBackend::TypeAndValue Saved;
        ~RestoreExpectedType() { Slot = std::move(Saved); }
    } restoreExpectedType{ declExpectedType, declExpectedType };
    declExpectedType = compiler->IsCoreUniqueType(parameterType.TypeName)
        ? LLVMBackend::TypeAndValue{} : parameterType;
    // `new W(1)`: the slot waiting for the W must not be taken by an object the default creates.
    struct HoldPendingResultSlot
    {
        LLVMBackend* Backend;
        llvm::Value* Dest = std::exchange(Backend->pendingCxxSretDest_, nullptr);
        llvm::Value* TargetDest = std::exchange(Backend->pendingCxxSretTargetDest_, nullptr);
        const void* CallSite = std::exchange(Backend->pendingCxxSretCallSite_, nullptr);
        std::string TypeName = std::exchange(Backend->pendingCxxSretTypeName_, {});
        bool ForFixedArray = std::exchange(Backend->pendingCxxSretForFixedArray_, false);
        bool Return = std::exchange(Backend->pendingCxxSretReturn_, false);
        ~HoldPendingResultSlot()
        {
            Backend->pendingCxxSretDest_ = Dest;
            Backend->pendingCxxSretTargetDest_ = TargetDest;
            Backend->pendingCxxSretCallSite_ = CallSite;
            Backend->pendingCxxSretTypeName_ = std::move(TypeName);
            Backend->pendingCxxSretForFixedArray_ = ForFixedArray;
            Backend->pendingCxxSretReturn_ = Return;
        }
    } holdPendingResultSlot{ compiler };
    auto savedSubstitutions = std::move(activeTypeSubstitutions);
    activeTypeSubstitutions = TypeSubstitutionMap{};
    for (const auto& [name, type] : defaultContext.TypeSubstitutions)
        activeTypeSubstitutions[name] = type;
    for (const auto& [name, depth] : defaultContext.TypeConstDepths)
        activeTypeSubstitutions.BindConstDepth(name, depth);
    struct RestoreTypeSubstitutions
    {
        TypeSubstitutionMap& Slot;
        TypeSubstitutionMap Saved;
        ~RestoreTypeSubstitutions() { Slot = std::move(Saved); }
    } restoreSubstitutions{ activeTypeSubstitutions, std::move(savedSubstitutions) };
    auto savedLambdaExpectedType = std::move(lambdaExpectedType);
    lambdaExpectedType = {};
    struct RestoreLambdaExpectedType
    {
        LLVMBackend::TypeAndValue& Slot;
        LLVMBackend::TypeAndValue Saved;
        ~RestoreLambdaExpectedType() { Slot = std::move(Saved); }
    } restoreLambdaExpectedType{ lambdaExpectedType, std::move(savedLambdaExpectedType) };
    if (parameterType.IsFunctionPointer)
        lambdaExpectedType = parameterType;
    else if (const auto* encoded = compiler->GetEncodedClosureType(parameterType.TypeName))
        lambdaExpectedType = *encoded;
    struct ReloadBoundArgument
    {
        size_t Index; llvm::Value* Slot; llvm::Type* Type; std::string Name;
    };
    struct ReloadBoundArguments
    {
        LLVMBackend& Compiler;
        std::vector<LLVMBackend::NamedVariable>& Arguments;
        std::vector<ReloadBoundArgument> Entries;
        ~ReloadBoundArguments()
        {
            if (Compiler.builder->GetInsertBlock() == nullptr
                || Compiler.stackNamedVariable.empty()) return;
            const auto& bound = Compiler.stackNamedVariable.front().functionArgument;
            for (const auto& entry : Entries)
            {
                // Only a formal the default moved from hands the callee a different value.
                auto found = bound.find(entry.Name);
                if (found == bound.end()
                    || (!found->second.IsMoved && !found->second.ExplicitlyMovedNull
                        && found->second.MovedFields.empty())) continue;
                auto& argument = Arguments[entry.Index];
                argument.Primary = Compiler.CreateLoad(entry.Type, entry.Slot);
                argument.BaseType = entry.Type;
            }
        }
    } reloadBound{ *compiler, earlierArguments, {} };
    auto& reloadBoundArguments = reloadBound.Entries;
    compiler->stackNamedVariable.emplace_back();
    auto& boundFrame = compiler->stackNamedVariable.back();
    for (size_t i = 0; i < earlierArguments.size()
         && i < parameterIndex && i < defaultContext.Parameters.size(); ++i)
    {
        const auto& formal = defaultContext.Parameters[i];
        if (formal.VariableName.empty()) continue;
        auto& actualArgument = earlierArguments[i];
        if (compiler->IsRawPointerToCoreUnique(actualArgument, formal))
        {
            llvm::Value* wrapped = compiler->CreateCoreUniqueFromRawPointerCall(actualArgument, formal);
            if (wrapped == nullptr) return {};
            actualArgument.Primary = wrapped;
            actualArgument.BaseType = wrapped->getType();
            actualArgument.Storage = nullptr;
            actualArgument.TypeAndValue = formal;
            actualArgument.TypeAndValue.VariableName.clear();
            actualArgument.IsRvalue = true;
            actualArgument.IsExplicitMove = false;
            actualArgument.IsDefaultParamForward = true;
        }
        auto argument = actualArgument;
        // An explicit `move y` argument already left y: the formal is a plain value in its own slot.
        const bool movedOutArgument = actualArgument.IsExplicitMove && !actualArgument.IsRvalue
            && actualArgument.Primary != nullptr && actualArgument.Primary->getType()->isStructTy()
            && !formal.Pointer && !formal.IsRvalueRef && !compiler->IsCxxRecord(formal.TypeName);
        if (movedOutArgument)
        {
            argument = LLVMBackend::NamedVariable{};
            argument.Primary = actualArgument.Primary;
            argument.BaseType = actualArgument.BaseType;
            argument.TypeAndValue = actualArgument.TypeAndValue;
        }
        ConvertBoundDefaultFormal(argument, formal,
            actualArgument.TypeAndValue.IsUnsignedInteger() != -1);
        argument.TypeAndValue = formal;
        argument.TypeAndValue.VariableName = formal.VariableName;
        argument.CallerName = formal.VariableName;
        argument.IsRvalue = false;
        argument.IsExplicitMove = false;
        // The formal is a named lvalue: `b = a` copies it and `move a` moves from it, never
        // re-passing the argument's own prvalue slot as a second owner.
        argument.IsCxxPrvalueTemp = false;
        argument.IsCxxPrvalueConditional = false;
        argument.IsCxxPrvalueSubobject = false;
        argument.IsCxxPrvaluePointerSubobject = false;
        argument.IsCxxDirectConstruction = false;
        argument.IsCxxMoveSelected = false;
        argument.IsCFlatBraceInitTemp = false;
        argument.IsDefaultParamForward = false;
        argument.IsDefaultArgument = false;
        argument.IsDirectMoveCall = false;
        argument.IsMoveCallResultJoin = false;
        argument.IsMovedArmCallResultJoin = false;
        argument.HasOwnedStructTempRange = false;
        if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
        if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
        if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyJoin = nullptr;
        // A temporary receiver reaches here with no home: a pointer value, or an object value. Give
        // it a slot holding the address, as a named receiver has (GetThisPointer reads that slot).
        if (formal.Pointer && argument.Storage == nullptr && argument.Primary != nullptr
            && !compiler->IsCxxRecord(formal.TypeName))
        {
            if (actualArgument.TypeAndValue.Pointer && argument.Primary->getType()->isPointerTy())
            {
                argument.Storage = compiler->CreateAlloca(argument.Primary->getType());
                compiler->builder->CreateStore(argument.Primary, argument.Storage);
                argument.Primary = nullptr;
            }
            else if (!actualArgument.TypeAndValue.Pointer && argument.Primary->getType()->isStructTy())
            {
                argument.Storage = compiler->CreateAlloca(argument.Primary->getType());
                compiler->builder->CreateStore(argument.Primary, argument.Storage);
                argument.Primary = nullptr;
            }
        }
        // A method receiver arrives as the object's address; `this` binds a slot holding it,
        // like a method body's own `this`, so a nested implicit-this call never loads the object.
        if (formal.Pointer && !actualArgument.TypeAndValue.Pointer
            && argument.Primary == nullptr && argument.Storage != nullptr
            && argument.Storage->getType()->isPointerTy())
        {
            auto* thisSlot = compiler->CreateAlloca(argument.Storage->getType());
            compiler->builder->CreateStore(argument.Storage, thisSlot);
            argument.Storage = thisSlot;
        }
        if (argument.Storage == nullptr && argument.Primary != nullptr
            && argument.Primary->getType()->isStructTy()
            && !formal.Pointer && !formal.IsRvalueRef
            && !compiler->IsCxxRecord(formal.TypeName))
        {
            argument.Storage = compiler->CreateAlloca(argument.Primary->getType());
            compiler->builder->CreateStore(argument.Primary, argument.Storage);
        }
        // A native struct value the call passes by value is re-read from the bound slot once the
        // default ran: a `move <formal>` default empties the very value the callee receives.
        if (actualArgument.Primary != nullptr && actualArgument.Primary->getType()->isStructTy()
            && argument.Storage != nullptr && !formal.Pointer && !formal.IsAlias
            && !formal.IsRvalueRef && !compiler->IsCxxRecord(formal.TypeName))
            reloadBoundArguments.push_back(
                { i, argument.Storage, actualArgument.Primary->getType(), formal.VariableName });
        argument.BindOrder = compiler->nextDeclSequence++;
        boundFrame.functionArgument.emplace(formal.VariableName, std::move(argument));
    }
    LLVMBackend::NamespaceScope namespaceScope(compiler, defaultContext.NamespaceName);
    struct RestoreDefaultArgumentLookup
    {
        bool& Slot;
        bool Saved;
        ~RestoreDefaultArgumentLookup() { Slot = Saved; }
    } restoreDefaultArgumentLookup{
        evaluatingCFlatDefaultArgument_, evaluatingCFlatDefaultArgument_ };
    evaluatingCFlatDefaultArgument_ = true;
    struct RestoreDefaultArgumentGlobals
    {
        LLVMBackend& Backend;
        std::vector<std::string>& Names;
        size_t Mark;
        ~RestoreDefaultArgumentGlobals()
        {
            for (size_t i = Mark; i < Names.size(); ++i)
            {
                Backend.globalNamedVariable.erase(Names[i]);
                Backend.globalVariableTypes.erase(Names[i]);
            }
            Names.resize(Mark);
        }
    } restoreDefaultArgumentGlobals{
        *compiler, cflatDefaultInjectedGlobals_, cflatDefaultInjectedGlobals_.size() };

    if (initializer->assignmentExpression() != nullptr)
    {
        // A sole `?:` C++ class default builds its selected arm in a parameter slot here, as the
        // wrapper's declaration does, so a later default sees a moved-from arm source.
        const bool cxxValueDefault = !parameterType.Pointer && !parameterType.IsAlias
            && !parameterType.IsRvalueRef && compiler->IsCxxRecord(parameterType.TypeName);
        llvm::Type* cxxRecordType = cxxValueDefault ? compiler->GetType(
            LLVMBackend::TypeAndValue{ .TypeName = parameterType.TypeName }) : nullptr;
        llvm::Value* ternarySlot = nullptr;
        if (cxxRecordType != nullptr && cxxRecordType->isSized()
            && SoleTernaryExpression(initializer->assignmentExpression()) != nullptr)
            ternarySlot = compiler->AllocaAtEntry(cxxRecordType, nullptr, "cxx.default.ternary");
        llvm::SaveAndRestore<llvm::Value*> ternaryDest(compiler->pendingCxxTernaryDeclDest_,
            ternarySlot != nullptr ? ternarySlot : compiler->pendingCxxTernaryDeclDest_);
        llvm::SaveAndRestore<std::string> ternaryType(compiler->pendingCxxTernaryDeclTypeName_,
            ternarySlot != nullptr ? parameterType.TypeName : compiler->pendingCxxTernaryDeclTypeName_);
        llvm::SaveAndRestore<bool> ternaryConsumed(compiler->pendingCxxTernaryDeclConsumed_,
            ternarySlot != nullptr ? false : compiler->pendingCxxTernaryDeclConsumed_);
        llvm::SaveAndRestore<bool> ternaryFailed(compiler->pendingCxxTernaryDeclFailed_,
            ternarySlot != nullptr ? false : compiler->pendingCxxTernaryDeclFailed_);
        std::optional<CallArgumentScope> joinDefaultScope;
        if (IsInterfaceJoinDefault(parameterType, initializer->assignmentExpression()))
        {
            declExpectedType = parameterType;
            joinDefaultScope.emplace(inCallArgument_, ternaryCallArgumentDepth_, callArgDestinationUnique_, true);
        }
        auto parsed = ParseAssignmentExpressionNamed(initializer->assignmentExpression());
        joinDefaultScope.reset();
        // A literal default keeps its identity: `P a = 0` ranks the constructors as `P(0)` does.
        LLVMBackend::StampLiteralIdentity(parsed, initializer->assignmentExpression()->getText());
        if (ternarySlot != nullptr && compiler->pendingCxxTernaryDeclConsumed_
            && !compiler->pendingCxxTernaryDeclFailed_)
        {
            LLVMBackend::NamedVariable built;
            built.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = parameterType.TypeName };
            built.BaseType = cxxRecordType;
            built.Primary = compiler->CreateLoad(cxxRecordType, ternarySlot);
            built.Storage = ternarySlot;
            built.IsRvalue = true;
            built.IsCxxPrvalueTemp = true;
            compiler->RegisterOwnedStructTemp(ternarySlot, parameterType.TypeName);
            return built;
        }
        // `move <object>` move-constructs the parameter here, so a later default reads the
        // moved-from source as C++ does; the call owns the result like any prvalue default.
        if (parsed.IsExplicitMove && parsed.Storage != nullptr && !parameterType.Pointer
            && !parameterType.IsAlias && !parameterType.IsRvalueRef
            && !parsed.TypeAndValue.Pointer
            && parsed.TypeAndValue.TypeName == parameterType.TypeName
            && compiler->IsCxxRecord(parameterType.TypeName))
        {
            llvm::Type* recordType = compiler->GetType(
                LLVMBackend::TypeAndValue{ .TypeName = parameterType.TypeName });
            if (recordType == nullptr || !recordType->isSized()) return {};
            auto* slot = compiler->AllocaAtEntry(recordType, nullptr, "cxx.default.move",
                compiler->module->getDataLayout().getABITypeAlign(recordType).value());
            std::string refusal;
            if (!compiler->EmitCxxExplicitMoveTransfer(parameterType.TypeName, slot, parsed.Storage,
                    compiler->CxxConstReceiverKind(parsed) != 0, false,
                    parsed.TypeAndValue.VariableName, refusal))
            {
                if (!refusal.empty()) compiler->LogError(refusal);
                return {};
            }
            LLVMBackend::NamedVariable moved;
            moved.TypeAndValue = LLVMBackend::TypeAndValue{ .TypeName = parameterType.TypeName };
            moved.BaseType = recordType;
            moved.Primary = compiler->CreateLoad(recordType, slot);
            moved.Storage = slot;
            moved.IsRvalue = true;
            moved.IsCxxPrvalueTemp = true;
            moved.IsCxxMoveSelected = true;
            compiler->RegisterOwnedStructTemp(slot, parameterType.TypeName);
            return moved;
        }
        if (compiler->IsCoreUniqueType(parameterType.TypeName)
            && parsed.Primary != nullptr
            && llvm::isa<llvm::ConstantPointerNull>(parsed.Primary))
        {
            LLVMBackend::DeclTypeAndValue defaultType;
            static_cast<LLVMBackend::TypeAndValue&>(defaultType) = parameterType;
            llvm::Value* value = GenerateDefaultValue(defaultType);
            if (value == nullptr) return {};
            parsed.TypeAndValue = parameterType;
            parsed.Primary = value;
            parsed.BaseType = value->getType();
            parsed.Storage = nullptr;
            parsed.IsRvalue = true;
            parsed.IsDefaultParamForward = true;
            return parsed;
        }
        if (parameterType.IsFatInterfaceValue()
            && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(parsed.Primary))
        {
            LLVMBackend::NamedVariable none;
            none.TypeAndValue = parameterType;
            if (!none.TypeAndValue.Pointer) none.TypeAndValue.IsAlias = false;
            none.Primary = compiler->NullInterfaceValue();
            none.BaseType = none.Primary->getType();
            none.IsRvalue = true;
            return none;
        }
        // A written argument arrives with its value read; a pointer slot must not stand in for the pointer.
        if (parsed.Primary == nullptr && parsed.Storage != nullptr
            && (parameterType.IsFatInterfaceValue()
                || (parameterType.Pointer && !parameterType.IsAlias && !parameterType.IsCxxRefToPointer
                    && parsed.TypeAndValue.Pointer)))
        {
            parsed.Primary = LoadNamedVariable(parsed);
            if (parsed.Primary != nullptr) parsed.BaseType = parsed.Primary->getType();
        }
        BoxClassJoinDefault(parsed, parameterType);
        return parsed;
    }

    if (initializer->Default() == nullptr && initializer->LeftBrace() == nullptr)
        return {};

    LLVMBackend::DeclTypeAndValue defaultType;
    static_cast<LLVMBackend::TypeAndValue&>(defaultType) = parameterType;
    defaultType.Initializer = initializer;
    const bool hasList = initializer->LeftBrace() != nullptr && initializer->initializerList() != nullptr;
    llvm::Value* freshSlot = hasList && !parameterType.Pointer
        ? EmitFreshBraceValue(parameterType.TypeName, initializer->initializerList()) : nullptr;
    llvm::Value* value = freshSlot != nullptr ? nullptr : GenerateDefaultValue(defaultType, initializer);
    if (hasList)
    {
        llvm::Value* slot = freshSlot;
        if (slot == nullptr)
        {
            if (value == nullptr) return {};
            slot = compiler->CreateAlloca(value->getType());
            compiler->CreateAssignment(value, slot);
            EmitConstructedFieldOverrides(slot, parameterType.TypeName, initializer->initializerList());
        }
        value = compiler->CreateLoad(slot);
        compiler->RegisterOwnedStructTemp(slot, parameterType.TypeName);
        LLVMBackend::NamedVariable result;
        result.TypeAndValue = parameterType;
        if (result.TypeAndValue.IsAlias && !result.TypeAndValue.Pointer)
            result.TypeAndValue.IsAlias = false;
        result.Primary = value;
        result.BaseType = value->getType();
        result.Storage = slot;
        result.IsRvalue = true;
        result.IsDefaultParamForward = true;
        result.IsCFlatBraceInitTemp = true;
        return result;
    }
    if (value == nullptr) return {};

    LLVMBackend::NamedVariable result;
    result.TypeAndValue = parameterType;
    if (result.TypeAndValue.IsAlias && !result.TypeAndValue.Pointer)
        result.TypeAndValue.IsAlias = false;
    result.Primary = value;
    result.BaseType = value->getType();
    if (value == compiler->lastCxxRetValue_ && compiler->lastCxxRetTemp_ != nullptr)
    {
        result.Storage = compiler->lastCxxRetTemp_;
        result.IsCxxPrvalueTemp = true;
    }
    else if (value == compiler->lastLoweredRetValue_
        && compiler->lastLoweredRetTemp_ != nullptr
        && !compiler->NativeCtorResultIsPlainValue(parameterType.TypeName))
    {
        result.Storage = compiler->lastLoweredRetTemp_;
        result.IsCxxPrvalueTemp = true;
    }
    result.IsRvalue = true;
    result.IsDefaultParamForward = true;
    return result;
}

void MainListener::GenerateDefaultParamOverloads(
        const std::string& name,
        const LLVMBackend::DeclTypeAndValue& returnType,
        const std::vector<LLVMBackend::DeclTypeAndValue>& params,
        bool varargs,
        size_t line,
        bool isMethod) {
        auto* compiler = Compiler();
        int firstDefault = -1;
        for (int i = 0; i < (int)params.size(); i++)
        {
            if (params[i].DefaultValue != nullptr)
            {
                firstDefault = i;
                break;
            }
        }

        if (firstDefault < 0)
            return;

        std::vector<LLVMBackend::TypeAndValue> fullParams(params.begin(), params.end());
        const std::string fullMangledName =
            compiler->ComputeMangledName(name, returnType, fullParams, varargs);
        auto& defaultContexts = compiler->cflatDefaultArgumentContexts[fullMangledName];
        defaultContexts.clear();
        defaultContexts.resize(params.size());
        std::vector<LLVMBackend::TypeAndValue> contextParams(params.begin(), params.end());
        for (size_t i = 0; i < params.size(); ++i)
            if (params[i].DefaultValue != nullptr)
                defaultContexts[i] = {
                    params[i].DefaultValue,
                    compiler->GetCurrentNamespace(),
                    contextParams,
                    activeTypeSubstitutions,
                    {} };
        for (auto& context : defaultContexts)
            for (const auto& [typeParam, _] : activeTypeSubstitutions)
                context.TypeConstDepths[typeParam] = activeTypeSubstitutions.ConstDepth(typeParam);

        std::vector<bool> defaultParamNeedsWrapper(params.size(), false);
        std::vector<bool> defaultParamReadsContext(params.size(), false);
        for (int cutoff = firstDefault; cutoff < (int)params.size(); cutoff++)
        {
            std::vector<LLVMBackend::TypeAndValue> wrapperParams(params.begin(), params.begin() + cutoff);

            /*
             * The slot this wrapper needs can already hold a body. CreateFunctionDefinition would
             * take its !fn->empty() early return, which pushes NO function scope - and the emission
             * below would then write into a foreign, terminated block and pop a scope frame it never
             * pushed, corrupting the scope stack (nondeterministic SIGABRT / SIGSEGV / "declared with
             * no enclosing scope"). Decide BEFORE the call instead.
             */
            std::string clashFile;
            size_t clashLine = 0;
            if (compiler->OverloadSlotIsDefined(name, returnType, wrapperParams, false, &clashFile, &clashLine))
            {
                // Line 0 is a compiler-synthesized definition (e.g. a union's default constructor):
                // yield to it silently, exactly as a duplicate synthesized body does elsewhere.
                if (clashLine == 0)
                    continue;
                compiler->LogError(std::format(
                    "'{}' with its parameter defaults filled in matches an overload that is already "
                    "defined at {}({}) - a call could mean either. Remove one of the two definitions, "
                    "or drop the default from a parameter so the two no longer overlap.",
                    name, clashFile, clashLine));
            }

            auto wrapperFn = compiler->CreateFunctionDefinition(
                name, returnType, wrapperParams, false, false, line, false, isMethod);
            if (auto table = compiler->functionTable.find(name);
                table != compiler->functionTable.end())
                for (auto& symbol : table->second)
                    if (symbol.Function == wrapperFn)
                    {
                        if (symbol.DefaultArguments.size() <= symbol.Parameters.size())
                            symbol.DefaultArguments.resize(symbol.Parameters.size() + 1);
                        symbol.DefaultArguments[symbol.Parameters.size()].kind =
                            "cflat_default_param_wrapper";
                        break;
                    }
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
            compiler->InitializeBlock(&wrapperFn->front(), false);
            // Fresh straight-line for the wrapper body; restore the enclosing walk's flag on exit.
            ReturnFlagGuard wrapperReturnFlagGuard(&straightLineReturned_);
            straightLineReturned_ = false;
            const auto wrapperTempMark = compiler->MarkOwnedTemps();

            // Clear each arg's VariableName: MatchFunction treats a non-empty VariableName as a
            // NAMED argument, which hard-errors on same-named methods of unrelated types instead of rejecting.
            std::vector<LLVMBackend::NamedVariable> callArgs;

            for (int i = 0; i < cutoff; i++)
            {
                auto arg = compiler->GetFunctionArgument(params[i].VariableName);
                arg.TypeAndValue.VariableName = "";   // forward positionally, never as a named arg
                arg.IsDefaultParamForward = true;
                // A 'move' parameter must forward AS a move, or the wrapper binds the borrow
                // overload and its own scope-exit teardown frees what the callee kept.
                if (params[i].IsMove)
                    arg.IsExplicitMove = true;
                callArgs.push_back(arg);
            }

            std::vector<std::tuple<size_t, llvm::Value*, std::string>> reloadDefaultArgs;
            for (int i = cutoff; i < (int)params.size(); i++)
            {
                const auto activeKey = std::make_pair(fullMangledName, static_cast<size_t>(i));
                const bool insertedActiveKey = params[i].DefaultValue != nullptr
                    && compiler->IsNativeCallSiteDefaultParam(params[i])
                    && compiler->activeCFlatDefaultArgumentEvaluations.insert(activeKey).second;
                struct RestoreActiveDefaultEvaluation
                {
                    std::set<std::pair<std::string, size_t>>& Active;
                    std::pair<std::string, size_t> Key;
                    bool Inserted;
                    ~RestoreActiveDefaultEvaluation()
                    {
                        if (Inserted) Active.erase(Key);
                    }
                } restoreActiveDefaultEvaluation{
                    compiler->activeCFlatDefaultArgumentEvaluations, activeKey, insertedActiveKey };
                auto* initCtx = params[i].DefaultValue;
                // The nullptr lowers as a pointer, not as an empty interface value: refuse it here.
                if (params[i].IsMove && params[i].IsFatInterfaceValue() && initCtx != nullptr
                    && IsNullptrLiteralExpressionTree(initCtx))
                    LogErrorContext(initCtx,
                        "a 'move' interface parameter cannot default to 'nullptr'; write 'default'");
                llvm::Value* defaultVal = nullptr;
                LLVMBackend::NamedVariable defaultArg;
                bool defaultIsUnsigned = false;
                bool nativeBraceTemp = false;   // a CFlat brace default, owned like a brace argument
                // By-value C++ class or CFlat holder default: its owned temps are wrapper-flushed.
                const bool cxxHolderDefault = !params[i].Pointer && !params[i].IsAlias
                    && !params[i].IsRvalueRef && compiler->HasCxxClassMember(params[i].TypeName);
                const bool cxxClassDefault = cxxHolderDefault && compiler->IsCxxRecord(params[i].TypeName);
                // A C++ class default is built into an owned slot like a 'T(args)' prvalue, so the
                // callee binds it as an owned argument and the wrapper flush destroys it.
                auto buildCxxDefaultSlot = [&](antlr4::ParserRuleContext* where, bool emptyBrace) {
                    const std::string& typeName = params[i].TypeName;
                    if (compiler->IsForeignNontrivialCxxClass(typeName)
                        && !compiler->HasTrivialCxxDtor(typeName)
                        && compiler->GetOrCreateCxxClassDestructor(typeName) == nullptr)
                    {
                        compiler->TryBindRefusedCxxMember(typeName, "__dtor");
                        if (compiler->GetOrCreateCxxClassDestructor(typeName) == nullptr)
                            LogErrorContext(where, std::format(
                                "cannot use a default of C++ class '{}': it has no destructor cflat can "
                                "call (the destructor is implicit or defined inline in the header)",
                                compiler->DisplayCxxClassName(typeName)));
                    }
                    auto* objectType = compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = typeName });
                    auto* slot = compiler->AllocaAtEntry(objectType, nullptr, "cxx.default.arg");
                    bool constructed = true;
                    if (emptyBrace)
                        EmitCxxEmptyBraceConstruct(slot, typeName, where, true);
                    else
                    {
                        std::string implicitCtorError;
                        compiler->TryBindCxxImplicitDefaultCtor(typeName, implicitCtorError);
                        if (!implicitCtorError.empty()) LogErrorContext(where, implicitCtorError);
                        const auto* ctor = compiler->FindCxxDefaultCtor(typeName);
                        if (ctor == nullptr)
                        {
                            LogErrorContext(where, std::format(
                                "C++ class '{}' has no default constructor cflat can call - write a "
                                "constructor call as the default instead", compiler->DisplayCxxClassName(typeName)));
                            constructed = false;
                        }
                        else
                            compiler->EmitCxxStructorCall(typeName, *ctor, slot, {});
                    }
                    if (constructed)
                        compiler->RegisterOwnedStructTemp(slot, typeName);
                    defaultArg = {};
                    defaultArg.BaseType = objectType;
                    defaultArg.Storage = slot;
                    defaultArg.IsRvalue = true;
                    defaultArg.IsCxxPrvalueTemp = true;
                    defaultVal = compiler->CreateLoad(objectType, slot);
                };
                auto buildCxxBraceDefaultSlot = [&](CFlatParser::InitializerContext* where,
                                                     CFlatParser::InitializerListContext* list) {
                    const std::string& typeName = params[i].TypeName;
                    std::vector<LLVMBackend::NamedVariable> elements;
                    std::vector<std::string> braceElementTargetTypes;
                    std::string braceSource;
                    bool unsupportedBraceShape = false;
                    std::function<void(CFlatParser::InitializerListContext*, const std::string&)>
                        collectElements;
                    std::function<bool(antlr4::tree::ParseTree*)> containsStringLiteral;
                    containsStringLiteral = [&](antlr4::tree::ParseTree* node) {
                        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
                            return terminal->getSymbol()->getType() == CFlatParser::StringLiteral;
                        for (auto* child : node->children)
                            if (containsStringLiteral(child)) return true;
                        return false;
                    };
                    collectElements = [&](CFlatParser::InitializerListContext* current,
                                          const std::string& currentType) {
                        braceSource += "{";
                        bool first = true;
                        size_t fieldIndex = 0;
                        for (auto* field : current->fieldInit())
                        {
                            if (!first) braceSource += ",";
                            first = false;
                            if (field->Identifier() != nullptr)
                                LogErrorContext(field,
                                    "C++ class parameter defaults support positional brace elements only");
                            if (field->initializerList() != nullptr)
                            {
                                unsupportedBraceShape = true;
                                std::string fieldType;
                                const std::string fieldName = compiler->CxxAggregateFlattenedFieldNameAt(
                                    currentType, fieldIndex);
                                if (!fieldName.empty())
                                    compiler->CxxRecordFieldTypeSpelling(currentType, fieldName, fieldType);
                                collectElements(field->initializerList(), fieldType);
                                ++fieldIndex;
                                continue;
                            }
                            if (field->LeftBrace() != nullptr
                                && field->assignmentExpression().empty())
                            {
                                unsupportedBraceShape = true;
                                braceSource += "{}";
                                ++fieldIndex;
                                continue;
                            }
                            auto fieldExpressions = field->assignmentExpression();
                            if (fieldExpressions.size() != 1)
                                LogErrorContext(field,
                                    "C++ class parameter defaults support positional brace elements only");
                            auto* expression = fieldExpressions.front();
                            braceSource += "__cflat_arg_" + std::to_string(elements.size()) + "__";
                            CxxCallArgumentParseStateScope argumentState(compiler);
                            CallArgumentScope callArgumentScope(inCallArgument_, ternaryCallArgumentDepth_, callArgDestinationUnique_, false);
                            CxxCallArgumentScope cxxBraceElementScope(inCxxCallArgument_, true);
                            CxxCallArgumentExpectedTypeScope elementExpectedType(
                                cxxCallArgumentExpectedType_, {});
                            auto element = ParseAssignmentExpressionNamed(expression);
                            llvm::Value* retTemp = compiler->lastCxxRetTemp_;
                            llvm::Value* retValue = compiler->lastCxxRetValue_;
                            if (retTemp != nullptr
                                && (element.Storage == retTemp || element.Primary == retValue))
                            {
                                element.Storage = retTemp;
                                element.IsRvalue = true;
                                element.IsCxxPrvalueTemp = !element.IsExplicitMove;
                            }
                            NormalizeCxxRvalueReferenceArgument(expression, element);
                            element.Primary = LoadNamedVariable(element);
                            element.BaseType = element.Primary != nullptr ? element.Primary->getType() : nullptr;
                            element.IsDefaultArgument = false;
                            if (element.TypeAndValue.TypeName.empty() && element.BaseType != nullptr)
                                element.TypeAndValue.TypeName = compiler->LlvmTypeToTypeName(element.BaseType);
                            const bool scalarElement = !element.TypeAndValue.Pointer
                                && !element.TypeAndValue.ElemPointer
                                && !element.TypeAndValue.IsCxxNullptrT
                                && !containsStringLiteral(expression)
                                && !llvm::isa_and_nonnull<llvm::ConstantPointerNull>(element.Primary)
                                && !compiler->IsCxxRecord(element.TypeAndValue.TypeName)
                                && (element.TypeAndValue.IsInteger() != -1
                                    || element.TypeAndValue.IsFloatingPoint() != -1);
                            if (!scalarElement) unsupportedBraceShape = true;
                            std::string targetSpelling;
                            bool targetIsReference = false;
                            const std::string fieldName = compiler->CxxAggregateFlattenedFieldNameAt(
                                currentType, fieldIndex);
                            if (!fieldName.empty())
                                compiler->CxxRecordFieldTypeSpelling(currentType, fieldName,
                                    targetSpelling, &targetIsReference);
                            PrepareCxxBraceElement(element, element.Primary, false, targetIsReference,
                                targetSpelling, braceElementTargetTypes);
                            elements.push_back(std::move(element));
                            ++fieldIndex;
                        }
                        braceSource += "}";
                    };
                    collectElements(list, typeName);
                    if (unsupportedBraceShape)
                        LogErrorContext(where,
                            "C++ class parameter defaults support scalar, non-null, non-string brace elements only");
                    std::string wrapperName;
                    std::string constructorError;
                    std::vector<size_t> forwardedElements;
                    if (!compiler->RequestCxxDirectBraceConstructor(
                            typeName, elements, braceSource, true, wrapperName, constructorError,
                            true, &forwardedElements, &braceElementTargetTypes))
                    {
                        if (constructorError.empty())
                            constructorError = std::format(
                                "C++ class '{}' has no constructor accepting this brace list",
                                compiler->DisplayCxxClassName(typeName));
                        LogErrorContext(where, constructorError);
                    }
                    auto* objectType = compiler->GetType(
                        LLVMBackend::TypeAndValue{ .TypeName = typeName });
                    auto* slot = compiler->AllocaAtEntry(objectType, nullptr, "cxx.default.brace");
                    LLVMBackend::NamedVariable self;
                    self.Primary = slot;
                    self.BaseType = slot->getType();
                    self.TypeAndValue.TypeName = typeName;
                    self.TypeAndValue.Pointer = true;
                    self.IsRvalue = true;
                    std::vector<LLVMBackend::NamedVariable> wrapperArguments{ self };
                    for (size_t index : forwardedElements)
                        wrapperArguments.push_back(elements[index]);
                    compiler->SetCurrentDebugLocation(where->getStart()->getLine());
                    compiler->CreateOverloadedFunctionCall(wrapperName, wrapperArguments);
                    compiler->RegisterOwnedStructTemp(slot, typeName);
                    defaultArg = {};
                    defaultArg.BaseType = objectType;
                    defaultArg.Storage = slot;
                    defaultArg.IsRvalue = true;
                    defaultArg.IsCxxPrvalueTemp = true;
                    defaultVal = compiler->CreateLoad(objectType, slot);
                };
                if (auto* ae = initCtx->assignmentExpression())
                {
                    // Default arguments are lowered in a synthesized forwarding wrapper, but a
                    // lambda literal still needs the declared parameter's function signature.
                    // Restore on LogError unwind so the wrapper cannot leak its context.
                    LambdaExpectedTypeRestoreGuard lambdaExpectedTypeRestore(&lambdaExpectedType);
                    DeclExpectedTypeScope defaultExpectedScope(&declExpectedType, params[i], true);
                    if (params[i].IsFunctionPointer)
                        lambdaExpectedType = params[i];
                    else if (const auto* encoded = compiler->GetEncodedClosureType(params[i].TypeName))
                        lambdaExpectedType = *encoded;
                    llvm::Value* defaultTernarySlot = nullptr;
                    if (cxxClassDefault && SoleTernaryExpression(ae) != nullptr)
                        defaultTernarySlot = compiler->AllocaAtEntry(
                            compiler->GetType(LLVMBackend::TypeAndValue{ .TypeName = params[i].TypeName }),
                            nullptr, "cxx.default.ternary");
                    struct DefaultTernaryDestinationScope
                    {
                        LLVMBackend* compiler;
                        llvm::Value* savedDest;
                        std::string savedType;
                        bool savedConsumed;
                        bool savedFailed;
                        DefaultTernaryDestinationScope(LLVMBackend* c, llvm::Value* dest,
                                                       const std::string& typeName)
                            : compiler(c), savedDest(c->pendingCxxTernaryDeclDest_),
                              savedType(c->pendingCxxTernaryDeclTypeName_),
                              savedConsumed(c->pendingCxxTernaryDeclConsumed_),
                              savedFailed(c->pendingCxxTernaryDeclFailed_)
                        {
                            if (dest == nullptr) return;
                            compiler->pendingCxxTernaryDeclDest_ = dest;
                            compiler->pendingCxxTernaryDeclTypeName_ = typeName;
                            compiler->pendingCxxTernaryDeclConsumed_ = false;
                            compiler->pendingCxxTernaryDeclFailed_ = false;
                        }
                        ~DefaultTernaryDestinationScope()
                        {
                            compiler->pendingCxxTernaryDeclDest_ = savedDest;
                            compiler->pendingCxxTernaryDeclTypeName_ = std::move(savedType);
                            compiler->pendingCxxTernaryDeclConsumed_ = savedConsumed;
                            compiler->pendingCxxTernaryDeclFailed_ = savedFailed;
                        }
                    } defaultTernaryDestination(compiler, defaultTernarySlot, params[i].TypeName);
                    // Parameter-DEFAULT leg of the code-value store gate: `f(Rec* p = ro)` put a
                    // code address in the omitted argument's slot and the body wrote through it.
                    LLVMBackend::NamedVariable defNV;
                    {
                        // The default is a full expression: its ++/-- land before the wrapper returns it.
                        FullExpressionPostfixScope defaultPostfix(this, ExpressionHasPostfixIncDec(ae));
                        struct RestoreDefaultParamObserver
                        {
                            std::function<void(const LLVMBackend::NamedVariable&, bool)>& Slot;
                            std::function<void(const LLVMBackend::NamedVariable&, bool)> Saved;
                            ~RestoreDefaultParamObserver() { Slot = std::move(Saved); }
                        } restore{ defaultParamResolutionObserver_, defaultParamResolutionObserver_ };
                        if (cutoff == i)
                            defaultParamResolutionObserver_ =
                                [&](const LLVMBackend::NamedVariable&, bool formalBinding) {
                                    defaultParamNeedsWrapper[i] = true;
                                    if (!formalBinding) defaultParamReadsContext[i] = true;
                                };
                        std::optional<CallArgumentScope> joinDefaultScope;
                        if (IsInterfaceJoinDefault(params[i], ae))
                            joinDefaultScope.emplace(inCallArgument_, ternaryCallArgumentDepth_,
                                                     callArgDestinationUnique_, true);
                        defNV = ParseAssignmentExpressionNamed(ae);
                        joinDefaultScope.reset();
                        // Converting-ctor plan part B: a native struct default of another type is
                        // the spelled `T(expr)`, as at the call argument it fills.
                        if (compiler->NativeConvertingCtorArgument(defNV, params[i], ae->getText()))
                        {
                            if (compiler->ConvertThroughNativeConvertingCtor(defNV, params[i],
                                    /*cxxValueClass*/ false, ae->getText())
                                != LLVMBackend::CxxConvertingCtorResult::Converted)
                                return;
                        }
                        else if (compiler->RefuseUnconvertibleNativeStructDefault(defNV, params[i], i))
                            return;
                    }
                    if (defaultTernarySlot != nullptr && compiler->pendingCxxTernaryDeclConsumed_
                        && !compiler->pendingCxxTernaryDeclFailed_)
                    {
                        auto* objectType = compiler->GetType(
                            LLVMBackend::TypeAndValue{ .TypeName = params[i].TypeName });
                        defNV.Primary = compiler->CreateLoad(objectType, defaultTernarySlot);
                        defNV.BaseType = objectType;
                        defNV.Storage = defaultTernarySlot;
                        defNV.IsRvalue = true;
                        defNV.IsCxxPrvalueTemp = true;
                        defNV.IsDefaultParamForward = true;
                        compiler->RegisterOwnedStructTemp(defaultTernarySlot, params[i].TypeName);
                    }
                    defaultArg = defNV;
                    defaultVal = LoadNamedVariable(defNV);
                    if (params[i].IsFatInterfaceValue()
                        && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(defaultVal))
                    {
                        defaultVal = compiler->NullInterfaceValue();
                        defNV = {};
                        defNV.TypeAndValue = params[i];
                        defNV.Primary = defaultVal;
                        defaultArg = defNV;
                    }
                    defaultIsUnsigned = defNV.TypeAndValue.IsUnsignedInteger() != -1;
                    // A default that yields a borrow (an alias-returning call, a computed pointer)
                    // stays in the wrapper: a call-site factory would return it past its referent.
                    if (cutoff == i && defaultVal != nullptr && !llvm::isa<llvm::Constant>(defaultVal)
                        && (defNV.TypeAndValue.Pointer || defNV.TypeAndValue.IsAlias
                            || defNV.TypeAndValue.IsArrayView || defNV.TypeAndValue.IsRvalueRef))
                        defaultParamNeedsWrapper[i] = true;
                    if (params[i].IsFunctionPointer
                        || compiler->GetEncodedClosureType(params[i].TypeName) != nullptr)
                    {
                        auto destination = defNV;
                        destination.TypeAndValue.VariableName = params[i].VariableName;
                        compiler->RejectLiteralZeroFunctionSlot(defaultVal, destination);
                        // A non-pointer default (`function<int(int)> f = 5`) is refused like a
                        // declaration initializer; the slot takes its null default instead of the store.
                        if (RejectImplicitPrimitiveToPointer(ae, params[i], defNV, defaultVal, "initialize",
                                std::format("parameter '{}'", params[i].VariableName)))
                        {
                            defaultVal = GenerateDefaultValue(params[i]);
                            defaultArg = {};
                            defNV = {};
                        }
                    }
                    RejectCodeValueIntoDataSlot(ae, defNV, params[i], "default-initialize",
                        std::format("parameter '{}' of", params[i].VariableName));
                    // Thin-function sibling of the gate above: a data pointer default for a
                    // thin 'function<>' destination would be called as code (7th ungated site).
                    if (defaultVal && !params[i].Pointer && params[i].ConstArraySize == 0
                        && defaultVal->getType()->isPointerTy() && !defaultVal->getType()->isStructTy())
                    {
                        const LLVMBackend::TypeAndValue* thinDest = nullptr;
                        if (params[i].IsFunctionPointer)
                            thinDest = &params[i];
                        else
                            thinDest = compiler->GetEncodedClosureType(params[i].TypeName);
                        if (thinDest && thinDest->IsThinFnPtr())
                            compiler->CheckThinFnPtrAssignProvenance(defaultVal, defNV,
                                std::format("'{}'", params[i].VariableName));
                        // Fat sibling: the parameter default never widens (see the doc
                        // comment), so a provable data pointer needs its own reject here.
                        else if (thinDest)
                            compiler->CheckFatClosureAssignProvenance(defaultVal, defNV,
                                std::format("'{}'", params[i].VariableName));
                    }
                }
                else if (initCtx->Default())
                {
                    if (cxxClassDefault) buildCxxDefaultSlot(initCtx, false);
                    else defaultVal = GenerateDefaultValue(params[i]);
                }
                else if (initCtx->LeftBrace() != nullptr)
                {
                    // Gated on the brace TOKEN so the EMPTY form ('int f(int x = {})') reaches
                    // this arm too - initializerList() is null for '{}' and it used to miss.
                    auto* initList = initCtx->initializerList();
                    /*
                     * An array VIEW is Pointer-flagged but is not a pointer target. Exempt it
                     * exactly as the declarator guard does: the empty form gets the declarator's
                     * own length message instead of naming a pointer that is not there, and the
                     * non-empty form - which the declarator supports by building backing storage,
                     * and which a parameter default cannot - says so rather than borrowing the
                     * pointer wording. Both LogErrorContext calls throw, so neither falls through.
                    */
                    if (params[i].IsArrayView)
                    {
                        LLVMBackend::TypeAndValue parameterBase = params[i];
                        parameterBase.Pointer = false;
                        parameterBase.ElemPointer = false;
                        parameterBase.PointerDepth = 0;
                        parameterBase.IsArrayView = false;
                        const std::string parameterBaseSpelling = SpellType(*compiler, parameterBase);
                        if (initList == nullptr)
                            LogErrorContext(initCtx, std::format(
                                "cannot infer the length of '{}[]' from an empty initializer list; "
                                "use an explicit size '{}[N]'",
                                parameterBaseSpelling, parameterBaseSpelling));
                        LogErrorContext(initCtx, std::format(
                            "a brace list is not supported as the default for the array-view "
                            "parameter '{}' of type '{}[]' - it would need backing storage the "
                            "default cannot own; use '= default' and fill it in the body",
                            params[i].VariableName, parameterBaseSpelling));
                    }

                    if (params[i].Pointer)
                    {
                        // Non-empty: field-inits through a POINTER alloca, so the caller gets the
                        // field bytes as 'p'. Empty: ambiguous between null and a default object.
                        std::string role = std::format("parameter default for '{}'", params[i].VariableName);
                        if (initList != nullptr)
                            LogPointerBraceInitReject(initCtx, role, params[i].TypeName,
                                DescribePointerDeclType(params[i]),
                                CanSuggestAllocation(initCtx, params[i]));
                        else
                            LogEmptyBraceOnPointerReject(initCtx, role, params[i]);
                    }

                    // Field initializer default: build the struct, apply overrides, pass by value.
                    if (cxxClassDefault && initList == nullptr) buildCxxDefaultSlot(initCtx, true);
                    else if (cxxClassDefault) buildCxxBraceDefaultSlot(initCtx, initList);
                    else defaultVal = GenerateDefaultValue(params[i]);
                    if (defaultVal && initList != nullptr && !cxxClassDefault)
                    {
                        auto* alloca = compiler->CreateAlloca(defaultVal->getType());
                        compiler->CreateAssignment(defaultVal, alloca);
                        {
                            // A brace element naming an earlier parameter keeps this default in the
                            // wrapper, exactly as an expression default does.
                            struct RestoreBraceObserver
                            {
                                std::function<void(const LLVMBackend::NamedVariable&, bool)>& Slot;
                                std::function<void(const LLVMBackend::NamedVariable&, bool)> Saved;
                                ~RestoreBraceObserver() { Slot = std::move(Saved); }
                            } restore{ defaultParamResolutionObserver_, defaultParamResolutionObserver_ };
                            if (cutoff == i)
                                defaultParamResolutionObserver_ =
                                    [&](const LLVMBackend::NamedVariable&, bool) {
                                        defaultParamNeedsWrapper[i] = true;
                                    };
                            EmitConstructedFieldOverrides(alloca, params[i].TypeName, initList);
                        }
                        defaultVal = compiler->CreateLoad(alloca);
                        nativeBraceTemp = true;
                    }
                }
                // An unsupported default-initializer spelling (notably an empty '= {}') leaves
                // defaultVal null, which the call below dereferences - diagnose instead of crashing.
                if (!defaultVal)
                    LogErrorContext(initCtx, std::format(
                        "cannot build the default value for parameter '{}' of type '{}' - this default "
                        "initializer form is not supported; use '= default' or an explicit expression",
                        params[i].VariableName, SpellType(*compiler, params[i])));

                if (initCtx->assignmentExpression() != nullptr && defaultVal != nullptr
                    && !params[i].Pointer && !params[i].ElemPointer)
                {
                    LLVMBackend::NamedVariable conversionArg = defaultArg;
                    conversionArg.Primary = defaultVal;
                    conversionArg.BaseType = defaultVal->getType();
                    if (defaultVal->getType()->isIntegerTy()
                        && conversionArg.TypeAndValue.TypeName != "bool")
                    {
                        const unsigned valueBits = defaultVal->getType()->getIntegerBitWidth();
                        if (conversionArg.TypeAndValue.IsInteger() != (int)valueBits
                            || (defaultIsUnsigned
                                != (conversionArg.TypeAndValue.IsUnsignedInteger() != -1)))
                        {
                            if (valueBits == 8) conversionArg.TypeAndValue.TypeName = defaultIsUnsigned ? "u8" : "i8";
                            else if (valueBits == 16) conversionArg.TypeAndValue.TypeName = defaultIsUnsigned ? "u16" : "i16";
                            else if (valueBits == 32) conversionArg.TypeAndValue.TypeName = defaultIsUnsigned ? "u32" : "i32";
                            else if (valueBits == 64) conversionArg.TypeAndValue.TypeName = defaultIsUnsigned ? "u64" : "i64";
                            else if (valueBits == 128) conversionArg.TypeAndValue.TypeName = defaultIsUnsigned ? "u128" : "i128";
                        }
                    }
                    const auto conversion = compiler->ClassifyScalarArgConversion(
                        conversionArg, params[i]);
                    if (conversion == LLVMBackend::ScalarArgConversion::EnumMismatch)
                        LogErrorContext(initCtx->assignmentExpression(), std::format(
                            "default argument for parameter '{}' has an incompatible enum type at a call",
                            params[i].VariableName));
                    else if (defaultVal->getType()->isIntegerTy()
                        && params[i].IsInteger() > 0 && params[i].TypeName != "bool")
                    {
                        // A constant default is judged by value, whether it is a literal or a
                        // loaded enumerator / macro; a nonconstant one converts like an initializer.
                        std::optional<llvm::APInt> constant;
                        if (auto* literal = llvm::dyn_cast<llvm::ConstantInt>(defaultVal))
                            constant = literal->getValue();
                        else
                        {
                            compiler->SetFoldingArrayDim(true);
                            auto folded = FoldCompileTimeIntWide(compiler, initCtx->assignmentExpression());
                            compiler->SetFoldingArrayDim(false);
                            // The fold sign-extends; an unsigned default (u8 enum 200) re-widens from its own width.
                            const unsigned defaultBits = defaultVal->getType()->getIntegerBitWidth();
                            if (folded)
                                constant = defaultIsUnsigned && defaultBits < 64
                                    ? llvm::APInt(64, (uint64_t)*folded, true).trunc(defaultBits).zext(64)
                                    : llvm::APInt(64, (uint64_t)*folded, /*isSigned*/ true);
                        }
                        if (constant)
                        {
                            const unsigned targetBits = (unsigned)params[i].IsInteger();
                            const bool targetUnsigned = params[i].IsUnsignedInteger() != -1;
                            bool fits = false;
                            // Same literal fit as an explicit argument: u8 takes -128..255 (f(-1) -> 255).
                            if (targetUnsigned)
                                fits = defaultIsUnsigned ? constant->getActiveBits() <= targetBits
                                    : (constant->isSignedIntN(targetBits)
                                        || (!constant->isNegative() && constant->getActiveBits() <= targetBits));
                            else if (defaultIsUnsigned)
                                fits = constant->getActiveBits() < targetBits;
                            else
                                fits = constant->isSignedIntN(targetBits);
                            if (!fits)
                                LogErrorContext(initCtx->assignmentExpression(), std::format(
                                    "default argument for parameter '{}' narrows to '{}' (no implicit "
                                    "narrowing at a call); cast it explicitly",
                                    params[i].VariableName, SpellType(*compiler, params[i])));
                        }
                    }
                }

                // A default value is a declaration initializer, so convert it into the
                // parameter's own slot exactly as an initializer does - the forwarding call
                // below claims the parameter's type, and an unconverted value (an i8 '2' for a
                // 'bool', an i16 '300' for a 'u8') reached the module verifier instead.
                // A floating default converts to the slot like a declaration initializer: float <->
                // double by rounding, to an integer slot refused exactly as an initializer is.
                if (defaultVal != nullptr && !params[i].Pointer && defaultVal->getType()->isFloatingPointTy())
                {
                    auto* slotType = compiler->GetType(params[i]);
                    if (slotType != nullptr && slotType->isIntegerTy(1))
                        defaultVal = compiler->CoerceToBoolCondition(defaultVal);
                    else if (slotType != nullptr && slotType->isIntegerTy())
                        compiler->RefuseImplicitFloatToInt(defaultVal, slotType, params[i].IsUnsignedInteger() != -1);
                    else if (slotType != nullptr && slotType->isFloatingPointTy() && slotType != defaultVal->getType())
                        defaultVal = compiler->builder->CreateFPCast(defaultVal, slotType);
                }
                if (defaultVal != nullptr && !params[i].Pointer && defaultVal->getType()->isIntegerTy())
                {
                    auto* slotType = compiler->GetType(params[i]);
                    if (slotType != nullptr && slotType->isIntegerTy() && slotType != defaultVal->getType())
                    {
                        unsigned slotBits = slotType->getIntegerBitWidth();
                        unsigned valueBits = defaultVal->getType()->getIntegerBitWidth();
                        if (slotBits == 1)
                            defaultVal = compiler->CoerceToBoolCondition(defaultVal);
                        else if (slotBits < valueBits)
                            defaultVal = compiler->builder->CreateTrunc(defaultVal, slotType);
                        else
                            defaultVal = compiler->Upconvert(defaultVal, slotType, defaultIsUnsigned);
                    }
                }

                LLVMBackend::NamedVariable namedVar = cxxHolderDefault ? defaultArg : LLVMBackend::NamedVariable{};
                namedVar.Primary = defaultVal;
                namedVar.BaseType = defaultVal ? defaultVal->getType() : nullptr;
                namedVar.TypeAndValue = params[i];
                namedVar.TypeAndValue.VariableName.clear();
                namedVar.IsCFlatBraceInitTemp = nativeBraceTemp;
                // The default is a value bound to the alias parameter, not an alias itself: the
                // call materializes and owns its slot as for an explicit `fa(N(5))`.
                if (params[i].IsAlias && !params[i].Pointer) namedVar.TypeAndValue.IsAlias = false;
                // Every call that omits the argument would free what the global still names.
                if (initCtx->assignmentExpression() != nullptr && !params[i].Pointer
                    && compiler->IsCoreUniqueType(params[i].TypeName) && !defaultArg.IsExplicitMove
                    && llvm::isa_and_nonnull<llvm::Constant>(defaultArg.Storage)
                    && (defaultArg.TypeAndValue.Pointer || defaultArg.TypeAndValue.IsInterface)
                    && compiler->IsInterfaceType(MangledGenericArgument(*compiler, params[i].TypeName)))
                    compiler->LogErrorMessage(
                        "cannot {} {} from borrowed value '{}' - the source still owns it; use 'new', "
                        "a 'move' expression, or a move-returning call",
                        { "initialize", SpellType(*compiler, params[i]), defaultArg.CallerName.empty()
                            ? defaultArg.TypeAndValue.VariableName : defaultArg.CallerName.get() });
                // The call boxes, lends or takes the default of an interface parameter as it does a
                // written argument, and unwraps an owner for a pointer one: it needs the default's own type.
                if (defaultVal != nullptr && initCtx->assignmentExpression() != nullptr
                    && (params[i].IsFatInterfaceValue()
                        || (!params[i].Pointer && compiler->IsCoreUniqueType(params[i].TypeName)
                            && defaultVal->getType() != compiler->GetType(params[i])
                            && (defaultArg.TypeAndValue.IsInterface
                                || compiler->IsCoreUniqueType(defaultArg.TypeAndValue.TypeName)
                                || !llvm::isa_and_nonnull<llvm::GlobalVariable>(defaultArg.Storage)))
                        || (params[i].Pointer && !defaultArg.TypeAndValue.Pointer
                            && compiler->IsCoreUniqueType(defaultArg.TypeAndValue.TypeName))))
                {
                    namedVar = defaultArg;
                    namedVar.Primary = defaultVal;
                    namedVar.BaseType = defaultVal->getType();
                    if (namedVar.CallerName.empty()) namedVar.CallerName = namedVar.TypeAndValue.VariableName;
                    namedVar.TypeAndValue.VariableName.clear();
                    BoxClassJoinDefault(namedVar, params[i]);
                }
                // A raw pointer default of a unique<T> parameter binds like a raw pointer argument:
                // the call constructs the owner, so it must keep the pointer's own type.
                if (!params[i].Pointer && compiler->IsCoreUniqueType(params[i].TypeName)
                    && defaultVal != nullptr && defaultVal->getType()->isPointerTy()
                    && (defaultArg.TypeAndValue.Pointer || llvm::isa<llvm::ConstantPointerNull>(defaultVal)))
                {
                    namedVar = defaultArg;
                    namedVar.Primary = defaultVal;
                    namedVar.BaseType = defaultVal->getType();
                    namedVar.TypeAndValue.VariableName.clear();
                }
                // Naming the PARAMETER type would sign-extend an unsigned default into a wider
                // slot; carry the default expression's own unsigned width instead.
                if (defaultIsUnsigned && defaultVal != nullptr && defaultVal->getType()->isIntegerTy()
                    && namedVar.TypeAndValue.IsUnsignedInteger() == -1)
                {
                    unsigned bits = defaultVal->getType()->getIntegerBitWidth();
                    if      (bits == 8)  namedVar.TypeAndValue.TypeName = "u8";
                    else if (bits == 16) namedVar.TypeAndValue.TypeName = "u16";
                    else if (bits == 32) namedVar.TypeAndValue.TypeName = "u32";
                    else if (bits == 64) namedVar.TypeAndValue.TypeName = "u64";
                    else if (bits == 128) namedVar.TypeAndValue.TypeName = "u128";
                }
                callArgs.push_back(namedVar);

                // A later default reads this formal as bound at the call: bind the computed value
                // under the formal's name (a plain view - the call above owns any temporary).
                if (defaultVal != nullptr && !params[i].VariableName.empty()
                    && !compiler->stackNamedVariable.empty())
                {
                    LLVMBackend::NamedVariable bound;
                    bound.TypeAndValue = params[i];
                    bound.TypeAndValue.IsMove = false;
                    if (!params[i].Pointer) bound.TypeAndValue.IsAlias = false;
                    bound.CallerName = params[i].VariableName;
                    bound.Primary = defaultVal;
                    bound.BaseType = defaultVal->getType();
                    bound.Storage = namedVar.Storage;
                    const auto formalView = bound.TypeAndValue;
                    if (params[i].IsFatInterfaceValue())   // the default's own type says how to view it
                    {
                        bound.TypeAndValue = namedVar.TypeAndValue;
                        bound.Primary = namedVar.Primary;
                    }
                    // A default still needing a call conversion (a converting constructor) stays
                    // unbound: a later default naming it reports it undefined.
                    if (ConvertBoundDefaultFormal(bound, params[i], defaultIsUnsigned))
                    {
                        bound.TypeAndValue = formalView;
                        if (bound.Storage == nullptr && bound.Primary->getType()->isStructTy())
                        {
                            bound.Storage = compiler->CreateAlloca(bound.Primary->getType());
                            compiler->builder->CreateStore(bound.Primary, bound.Storage);
                            // Forward what the slot holds after later defaults (a `move` empties it).
                            if (callArgs.back().Primary == defaultVal && bound.Primary == defaultVal)
                                reloadDefaultArgs.push_back(
                                    { callArgs.size() - 1, bound.Storage, params[i].VariableName });
                        }
                        bound.BindOrder = compiler->nextDeclSequence++;
                        compiler->stackNamedVariable.back().functionArgument.insert_or_assign(
                            params[i].VariableName, std::move(bound));
                    }
                }
            }

            for (const auto& [index, slot, name] : reloadDefaultArgs)
            {
                const auto& bound = compiler->stackNamedVariable.back().functionArgument;
                auto found = bound.find(name);
                if (found == bound.end()
                    || (!found->second.IsMoved && !found->second.ExplicitlyMovedNull
                        && found->second.MovedFields.empty())) continue;
                auto* type = callArgs[index].Primary->getType();
                callArgs[index].Primary = compiler->CreateLoad(type, slot);
            }

            // The prefix frame forwards move params and MS-ABI C++ values; the callee owns destruction.
            if (!compiler->stackNamedVariable.empty())
                for (int i = 0; i < cutoff; ++i)
                {
                    const bool calleeDestroysForwardedCxxValue = !params[i].Pointer
                        && !params[i].IsAlias && !params[i].IsRvalueRef
                        && compiler->IsForeignNontrivialCxxClass(params[i].TypeName)
                        && compiler->IsCxxParamDestroyedInCallee(params[i].TypeName);
                    if (!(params[i].IsMove && !params[i].Pointer && !params[i].IsAlias)
                        && !calleeDestroysForwardedCxxValue)
                        continue;
                    if (auto it = compiler->stackNamedVariable.back().functionArgument.find(
                            params[i].VariableName);
                        it != compiler->stackNamedVariable.back().functionArgument.end())
                        it->second.IsOwningStruct = false;
                }

            // `void*` is a pointer return: it must take the value arm below, not the void arm.
            if (returnType.TypeName == "void" && !returnType.Pointer)
            {
                compiler->CreateOverloadedFunctionCall(name, callArgs);
                // The wrapper is the caller of the full overload: it destroys the default temps.
                compiler->FlushOwnedTempsSince(wrapperTempMark, nullptr);
                compiler->CreateReturnCall(nullptr);
            }
            else
            {
                // A C++-lowered result (a struct with a C++ field) is built straight into this
                // wrapper's own sret slot: a bit-copy of a temporary would dangle self-pointers.
                const auto& recipe = compiler->currentFunctionAbiRecipe;
                const bool sretWrapper = compiler->ReturnsViaSretAbi(returnType.TypeName)
                    && recipe.hasLowering && recipe.retSlot.kind == LLVMBackend::AbiSlot::SRetReturn
                    && compiler->currentFunction != nullptr;
                if (sretWrapper)
                {
                    llvm::Value* sretDest = compiler->currentFunction->getArg(
                        compiler->SRetArgIndex(recipe));
                    compiler->pendingCxxSretDest_ = sretDest;
                    compiler->pendingCxxSretTypeName_ = returnType.TypeName;
                    compiler->pendingCxxSretReturn_ = true;
                    compiler->pendingCxxSretForFixedArray_ = true;
                }
                auto result = compiler->CreateOverloadedFunctionCall(name, callArgs);
                const bool builtInPlace = sretWrapper && compiler->pendingCxxSretDest_ == nullptr;
                if (sretWrapper)
                {
                    compiler->pendingCxxSretDest_ = nullptr;
                    compiler->pendingCxxSretTypeName_.clear();
                    compiler->pendingCxxSretReturn_ = false;
                    compiler->pendingCxxSretForFixedArray_ = false;
                }
                // A result that can borrow from a default (alias, pointer, view) must not outlive it:
                // those native temps leak rather than dangle. Call-site evaluable defaults never get here.
                if (compiler->TypeCanCarryBorrow(returnType))
                    compiler->DropNonCxxOwnedTempsSince(wrapperTempMark);
                compiler->FlushOwnedTempsSince(wrapperTempMark,
                    builtInPlace ? nullptr : result, nullptr, true);
                compiler->CreateReturnCall(builtInPlace ? nullptr : result);
            }

            compiler->CreateBlockBreak(nullptr, true);
            compiler->ClearCurrentSubprogram();
        }

        bool hasCallSiteDefault = false;
        for (size_t i = 0; i < params.size() && !hasCallSiteDefault; ++i)
        {
            const auto& param = params[i];
            if (param.DefaultValue == nullptr) continue;
            const bool cxxClassDefault = !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && compiler->HasCxxClassMember(param.TypeName) && compiler->IsCxxRecord(param.TypeName);
            hasCallSiteDefault = cxxClassDefault || compiler->IsNativeCallSiteDefaultParam(param);
        }
        if (!hasCallSiteDefault)
            return;

        std::vector<std::string> factoryNames(params.size());
        for (size_t i = 0; i < params.size(); ++i)
        {
            auto* initCtx = params[i].DefaultValue;
            if (initCtx == nullptr || defaultParamNeedsWrapper[i]) continue;
            const bool cxxHolderDefault = !params[i].Pointer && !params[i].IsAlias
                && !params[i].IsRvalueRef && compiler->HasCxxClassMember(params[i].TypeName);
            const bool cxxClassDefault = cxxHolderDefault && compiler->IsCxxRecord(params[i].TypeName);
            if (!cxxClassDefault && compiler->IsNativeCallSiteDefaultParam(params[i])) continue;
            if (cxxHolderDefault && !cxxClassDefault) continue;
            const bool hasExpression = initCtx->assignmentExpression() != nullptr;
            const bool isDefault = initCtx->Default() != nullptr;
            const bool emptyBrace = initCtx->LeftBrace() != nullptr
                && initCtx->initializerList() == nullptr;
            const bool cxxEmptyBrace = cxxClassDefault && emptyBrace
                && compiler->ReturnsViaInPlaceSret(params[i].TypeName);
            const bool cxxBraceDefault = cxxClassDefault && initCtx->LeftBrace() != nullptr
                && initCtx->initializerList() != nullptr
                && compiler->ReturnsViaInPlaceSret(params[i].TypeName);
            // A CFlat brace default `N d = {.v = 5}` is rebuilt in the factory and returned by value.
            const bool nativeBraceDefault = !cxxHolderDefault && !params[i].Pointer
                && initCtx->LeftBrace() != nullptr && initCtx->initializerList() != nullptr;
            if (!hasExpression && !isDefault
                && !cxxBraceDefault && !nativeBraceDefault
                && !(emptyBrace && (!cxxClassDefault || cxxEmptyBrace)))
                continue;

            std::string qualifiedName = compiler->ResolveQualifiedName(name);
            const size_t namespaceEnd = qualifiedName.rfind('.');
            const std::string namespacePrefix = namespaceEnd == std::string::npos
                ? std::string() : qualifiedName.substr(0, namespaceEnd + 1);
            std::string helperName;
            do
            {
                helperName = namespacePrefix + "__cflat_callsite_default_"
                    + std::to_string(++defaultCallSiteFactoryCounter_);
            }
            while (compiler->functionTable.contains(helperName));

            LLVMBackend::TypeAndValue helperReturn = params[i];
            helperReturn.VariableName.clear();
            // The factory hands the caller a value; the call binds an alias or move parameter to it.
            if (!helperReturn.Pointer) helperReturn.IsAlias = false;
            helperReturn.IsMove = false;
            auto* helperFn = compiler->CreateFunctionDefinition(
                helperName, helperReturn, {}, false, false, initCtx->getStart()->getLine());
            ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
            compiler->InitializeBlock(&helperFn->front(), false);
            ReturnFlagGuard helperReturnFlagGuard(&straightLineReturned_);
            straightLineReturned_ = false;
            if (hasExpression)
                EmitReturnExpression(initCtx, initCtx->assignmentExpression(), initCtx->getText());
            else if (isDefault)
                EmitReturnExpression(initCtx, nullptr, "", true);
            else if (cxxEmptyBrace)
            {
                const auto& recipe = compiler->currentFunctionAbiRecipe;
                if (recipe.hasLowering && recipe.retSlot.kind == LLVMBackend::AbiSlot::SRetReturn)
                {
                    auto* destination = compiler->currentFunction->getArg(
                        compiler->SRetArgIndex(recipe));
                    EmitCxxEmptyBraceConstruct(destination, params[i].TypeName, initCtx, true);
                    compiler->CreateReturnCall(nullptr);
                }
                else
                    LogErrorContext(initCtx, "cannot build the C++ class default in its caller slot");
            }
            else if (nativeBraceDefault)
            {
                llvm::Value* braceValue = GenerateDefaultValue(params[i]);
                if (braceValue == nullptr)
                    LogErrorContext(initCtx, "cannot build the default value in its caller slot");
                else
                {
                    auto* braceSlot = compiler->CreateAlloca(braceValue->getType());
                    compiler->CreateAssignment(braceValue, braceSlot);
                    EmitConstructedFieldOverrides(braceSlot, params[i].TypeName,
                        initCtx->initializerList());
                    compiler->CreateReturnCall(compiler->CreateLoad(braceSlot));
                }
            }
            else if (cxxBraceDefault)
            {
                const auto& recipe = compiler->currentFunctionAbiRecipe;
                if (recipe.hasLowering && recipe.retSlot.kind == LLVMBackend::AbiSlot::SRetReturn)
                {
                    auto* destination = compiler->currentFunction->getArg(
                        compiler->SRetArgIndex(recipe));
                    const auto elementTempMark = compiler->MarkOwnedTemps();
                    if (!TryEmitForeignCxxAggregateBraceInit(params[i].TypeName,
                            initCtx->initializerList(), initCtx, destination, true))
                        LogErrorContext(initCtx, "cannot build the C++ class default in its caller slot");
                    // Scalar elements only, so element temps (`{mkN(7).v}`) die with the factory.
                    compiler->FlushOwnedTempsSince(elementTempMark, nullptr);
                    compiler->CreateReturnCall(nullptr);
                }
                else
                    LogErrorContext(initCtx, "cannot build the C++ class default in its caller slot");
            }
            else
                EmitReturnExpression(initCtx, nullptr, "", true);
            compiler->CreateBlockBreak(nullptr, true);
            compiler->ClearCurrentSubprogram();
            factoryNames[i] = std::move(helperName);
        }

        if (auto table = compiler->functionTable.find(name); table != compiler->functionTable.end())
            for (auto& symbol : table->second)
                if (symbol.UniqueName == fullMangledName)
                {
                    symbol.DefaultArguments.assign(
                        params.size(), cflat_cinterop::RawDefaultArg{});
                    for (size_t i = 0; i < factoryNames.size(); ++i)
                        if (!factoryNames[i].empty())
                        {
                            symbol.DefaultArguments[i].kind = "cflat_callsite";
                            symbol.DefaultArguments[i].value = factoryNames[i];
                        }
                        else if (params[i].DefaultValue != nullptr
                            && compiler->IsNativeCallSiteDefaultParam(params[i]))
                            symbol.DefaultArguments[i].kind = "cflat_callsite";
                        else if (defaultParamNeedsWrapper[i] && !defaultParamReadsContext[i]
                            && params[i].DefaultValue != nullptr
                            && params[i].DefaultValue->assignmentExpression() != nullptr
                            && !params[i].Pointer && !params[i].IsAlias && !params[i].IsRvalueRef
                            && (params[i].IsPrimitive()
                                || (compiler->HasCxxClassMember(params[i].TypeName)
                                    && compiler->IsCxxRecord(params[i].TypeName))))
                        {
                            // A C++ class or scalar default naming an earlier formal is evaluated
                            // inline at the call site: its temporaries live to the caller's statement.
                            symbol.DefaultArguments[i].kind = "cflat_callsite";
                            compiler->cflatDefaultArgumentContexts[fullMangledName][i]
                                .InlineReadsFormal = true;
                        }
                    break;
                }
    }

int MainListener::EvaluateIfConstForSink(CFlatParser::ExpressionContext* expr) {
        if (expr == nullptr) return -1;
        // Runs PRE-BODY, when the builder points at a FOREIGN, already-terminated function block.
        // Route through the shared evaluator with forceScratch=true so every emitted leaf lands in
        // a throwaway function - never leaking instructions past that foreign block's terminator -
        // and suppress=true so an ill-formed condition (e.g. a not-yet-in-scope local) is silently
        // "cannot decide" here, to be re-evaluated and reported at real body codegen.
        auto v = EvalIfConstConstant(expr, /*forceScratch*/ true, /*suppress*/ true);
        if (!v) return -1;
        return (*v != 0) ? 1 : 0;
    }

IfConstEvaluator MainListener::SinkIfConstEvaluator() {
        // Several walks over one body ask for the same conditions. A decided one cannot change; an
        // undecided one may become decidable, so it is asked again.
        return [this, decided = std::make_shared<std::unordered_map<CFlatParser::ExpressionContext*, int>>()]
            (CFlatParser::ExpressionContext* e) {
                if (auto known = decided->find(e); known != decided->end()) return known->second;
                const int value = EvaluateIfConstForSink(e);
                if (value >= 0) decided->emplace(e, value);
                return value;
            };
    }

MainListener::EmissionMark MainListener::MarkEmission(llvm::IRBuilderBase& builder) {
        // O(1): positions only, so an audit costs the size of the region, never the function.
        EmissionMark mark;
        mark.Block = builder.GetInsertBlock();
        if (mark.Block == nullptr || mark.Block->getParent() == nullptr) return mark;
        mark.Last = mark.Block->empty() ? nullptr : &mark.Block->back();
        llvm::Function* fn = mark.Block->getParent();
        mark.LastBlock = &fn->back();
        llvm::BasicBlock& entry = fn->getEntryBlock();
        mark.EntryFirst = entry.empty() ? nullptr : &entry.front();
        return mark;
    }

bool MainListener::EmittedSideEffect(const EmissionMark& mark) {
        if (mark.Block == nullptr || mark.Block->getParent() == nullptr) return false;
        llvm::Function* fn = mark.Block->getParent();
        // The region: Block after Last, every block appended after LastBlock, and the allocas
        // AllocaAtEntry put at the entry front (above EntryFirst) while the region was open.
        std::vector<llvm::Instruction*> region;
        auto from = mark.Last != nullptr ? std::next(mark.Last->getIterator()) : mark.Block->begin();
        for (auto it = from; it != mark.Block->end(); ++it) region.push_back(&*it);
        if (mark.LastBlock != nullptr)
            for (auto bb = std::next(mark.LastBlock->getIterator()); bb != fn->end(); ++bb)
                if (&*bb != mark.Block)
                    for (auto& inst : *bb) region.push_back(&inst);
        std::unordered_set<const llvm::AllocaInst*> created;
        if (mark.EntryFirst != nullptr && mark.EntryFirst->getParent() == &fn->getEntryBlock())
            for (auto& inst : fn->getEntryBlock())
            {
                if (&inst == mark.EntryFirst) break;
                if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(&inst)) created.insert(slot);
            }
        for (auto* inst : region)
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(inst)) created.insert(slot);
        std::unordered_set<const llvm::Instruction*> inRegion(region.begin(), region.end());
        // Scratch = a slot the evaluation itself created (never a local declared before it, whose
        // later uses are not emitted yet), every user inside the region.
        auto isScratchSlot = [&](const llvm::Value* ptr) {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(ptr->stripPointerCasts());
            if (slot == nullptr || !created.count(slot)) return false;
            for (const auto* user : slot->users())
            {
                auto* ui = llvm::dyn_cast<llvm::Instruction>(user);
                if (ui == nullptr || (!inRegion.count(ui) && !llvm::isa<llvm::IntrinsicInst>(ui)))
                    return false;
            }
            return true;
        };
        for (auto* inst : region)
        {
            if (!inst->mayHaveSideEffects()) continue;
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(inst))
            {
                if (isScratchSlot(store->getPointerOperand())) continue;
                return true;
            }
            if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(inst))
                if (intrinsic->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(intrinsic)
                    || intrinsic->getIntrinsicID() == llvm::Intrinsic::assume)
                    continue;
            return true;
        }
        return false;
    }

std::optional<int64_t> MainListener::EmitAndFoldIfConstLeaf(antlr4::tree::ParseTree* node, bool forceScratch, bool suppress,
                                                            bool* sideEffect) {
        if (node == nullptr) return std::nullopt;
        if (sideEffect != nullptr) *sideEffect = false;
        auto* compiler = Compiler();
        auto admitConstGlobal = [&](llvm::Value* value) {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
            auto* global = load == nullptr ? nullptr
                : llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand());
            int64_t ignored = 0;
            if (global != nullptr
                && compiler->TryGetConstGlobalInt(std::string(global->getName()), ignored))
                constFoldableGlobals_.insert(std::string(global->getName()));
        };

        // Statement scope (a LIVE insert block that is the function body currently being emitted):
        // emit into it directly, exactly as the pre-evaluator code did. The dead leaf IR left
        // behind is harmless (a plain if-const decision, later DCE'd). forceScratch overrides this
        // for the owning-sink pre-body scan, where the "current" block is a FOREIGN, already-
        // terminated function block; emitting there would leak instructions past its terminator.
        // Liveness (not just non-null) is required: at FILE / member / interface scope the builder
        // still points at the last, already-terminated block of the previously emitted function.
        if (!forceScratch && compiler->IsInsertBlockLive())
        {
            const EmissionMark mark = MarkEmission(*compiler->builder);
            llvm::Value* v = nullptr;
            bool pendingPostfix = false;
            {
                PendingPostfixScope postfixScope(this);
                v = EmitIfConstLeafValue(node);
                pendingPostfix = !PlusPlus.empty();
            }
            if (pendingPostfix || EmittedSideEffect(mark))
            {
                if (sideEffect != nullptr) *sideEffect = true;
                return std::nullopt;
            }
            admitConstGlobal(v);
            uint64_t folded = 0;
            if (v && TryFoldConstInt(v, folded, &constFoldableGlobals_,
                                             &compiler->ImportedEnumeratorGlobals()))
                return (int64_t)folded;
            return std::nullopt;
        }

        // No usable insert block - null, or terminated (declaration / member / interface scope, or
        // dead code after a return) - or forceScratch: emit into a throwaway function
        // (mirrors EvalGlobalArrayDim) so the builder has a valid, private
        // block. This is the crash fix - a global/enum load can no longer dereference a null insert
        // block - and it also keeps the owning-sink scan from corrupting a foreign function.
        auto savedState = compiler->SaveBuilderState();
        auto* savedFn = compiler->currentFunction;
        auto* voidTy = llvm::FunctionType::get(compiler->builder->getVoidTy(), false);
        auto* tmpFn = llvm::Function::Create(
            voidTy, llvm::Function::PrivateLinkage, "__if_const_eval_tmp", compiler->module.get());
        ConditionalCallMoveSlotFunctionScope conditionalCallMoveSlotScope(deferredConditionalCallMoveSlot_);
        auto* tmpBB = llvm::BasicBlock::Create(*compiler->context, "entry", tmpFn);
        compiler->builder->SetInsertPoint(tmpBB);
        compiler->currentFunction = tmpFn;
        bool savedSuppress = compiler->suppressErrors_;
        if (suppress) compiler->suppressErrors_ = true;

        std::optional<int64_t> result = std::nullopt;
        try
        {
            llvm::Value* v = nullptr;
            bool pendingPostfix = false;
            {
                PendingPostfixScope postfixScope(this);
                v = EmitIfConstLeafValue(node);
                pendingPostfix = !PlusPlus.empty();
            }
            admitConstGlobal(v);
            uint64_t folded = 0;
            if (pendingPostfix || EmittedSideEffect(EmissionMark{ tmpBB, nullptr, tmpBB, nullptr }))
            {
                if (sideEffect != nullptr) *sideEffect = true;
            }
            else if (v && TryFoldConstInt(v, folded, &constFoldableGlobals_,
                                          &compiler->ImportedEnumeratorGlobals()))
                result = (int64_t)folded;
        }
        catch (const SpeculativeEvalAbort&) { if (sideEffect != nullptr) *sideEffect = true; }
        catch (...)
        {
            compiler->suppressErrors_ = savedSuppress;
            compiler->currentFunction = savedFn;
            tmpFn->eraseFromParent();
            compiler->RestoreBuilderState(savedState);
            throw;
        }
        compiler->suppressErrors_ = savedSuppress;
        compiler->currentFunction = savedFn;
        tmpFn->eraseFromParent();
        compiler->RestoreBuilderState(savedState);
        return result;
    }

llvm::Value* MainListener::EmitIfConstLeafValue(antlr4::tree::ParseTree* node) {
        if (auto* i = RuleAs<CFlatParser::InclusiveOrExpressionContext>(node))
            return ParseInclusiveOrExpression(i);
        if (auto* a = RuleAs<CFlatParser::LogicalAndExpressionContext>(node))
            return ParseLogicalAndExpression(a);
        if (auto* o = RuleAs<CFlatParser::LogicalOrExpressionContext>(node))
            return ParseLogicalOrExpression(o);
        if (auto* c = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
            return ParseConditionalExpression(c);
        if (auto* asn = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
            return ParseAssignmentExpression(asn);
        if (auto* e = RuleAs<CFlatParser::ExpressionContext>(node))
            return ParseExpression(e);
        return nullptr;
    }

std::optional<int64_t> MainListener::EvalIfConstConstant(antlr4::tree::ParseTree* node, bool forceScratch, bool suppress) {
        if (node == nullptr) return std::nullopt;
        AdlSuppressScope constantFold(nativeConstantFoldDepth_, true);

        if (auto* c = RuleAs<CFlatParser::ConditionalExpressionContext>(node))
        {
            // Ternary `cond ? a : b` short-circuits to one arm; `x ?? y` is not an integer const.
            if (c->expression() != nullptr)
            {
                auto cond = EvalIfConstConstant(c->logicalOrExpression(), forceScratch, suppress);
                if (!cond) return std::nullopt;
                return (*cond != 0) ? EvalIfConstConstant(c->expression(), forceScratch, suppress)
                                    : EvalIfConstConstant(c->conditionalExpression(), forceScratch, suppress);
            }
            if (c->children.size() > 1) return std::nullopt;  // `??` null-coalescing
            return EvalIfConstConstant(c->logicalOrExpression(), forceScratch, suppress);
        }
        if (auto* o = RuleAs<CFlatParser::LogicalOrExpressionContext>(node))
        {
            auto operands = o->logicalAndExpression();
            if (operands.size() == 1) return EvalIfConstConstant(operands[0], forceScratch, suppress);
            // OR: any known-true wins; all-known-false is false; otherwise undecidable.
            bool allKnownFalse = true;
            for (auto* op : operands)
            {
                auto v = EvalIfConstConstant(op, forceScratch, suppress);
                if (v && *v != 0) return (int64_t)1;
                if (!v) allKnownFalse = false;
            }
            return allKnownFalse ? std::optional<int64_t>(0) : std::nullopt;
        }
        if (auto* a = RuleAs<CFlatParser::LogicalAndExpressionContext>(node))
        {
            auto operands = a->inclusiveOrExpression();
            if (operands.size() == 1) return EvalIfConstConstant(operands[0], forceScratch, suppress);
            // AND: any known-false wins; all-known-true is true; otherwise undecidable.
            bool allKnownTrue = true;
            for (auto* op : operands)
            {
                auto v = EvalIfConstConstant(op, forceScratch, suppress);
                if (v && *v == 0) return (int64_t)0;
                if (!v) allKnownTrue = false;
            }
            return allKnownTrue ? std::optional<int64_t>(1) : std::nullopt;
        }
        if (auto* e = RuleAs<CFlatParser::ExpressionContext>(node))
            return EvalIfConstConstant(e->assignmentExpression(), forceScratch, suppress);
        if (auto* asn = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
        {
            if (asn->conditionalExpression() != nullptr)
                return EvalIfConstConstant(asn->conditionalExpression(), forceScratch, suppress);
            return std::nullopt;  // an actual assignment is not a constant
        }
        // Nested groups fold in the scanner folder before emission (their IR joins are not a
        // constant and would leave throwaway blocks in a live function).
        if (IsGroupedFoldCandidate(node))
            if (auto folded = FoldIfConstChecked(Compiler(), node)) return folded;
        // Other constant expressions still use codegen folding (sizeof, imported constants, etc.).
        bool sideEffect = false;
        if (auto folded = EmitAndFoldIfConstLeaf(node, forceScratch, suppress, &sideEffect))
            return folded;
        // A C++ static data member read is a load codegen cannot fold: the scanner folder decides
        // it, unless the leaf wrote state (a postfix ++ the scanner would fold away) or holds a
        // typed cast (the int64 folder would lose its signedness).
        if (sideEffect || !HasNoTypedCast(node)) return std::nullopt;
        return FoldIfConstChecked(Compiler(), node);
    }

int MainListener::DecideIfConstCondition(CFlatParser::ExpressionContext* expr) {
        auto v = EvalIfConstConstant(expr, /*forceScratch*/ false, /*suppress*/ false);
        if (!v) return -1;
        return (*v != 0) ? 1 : 0;
    }
