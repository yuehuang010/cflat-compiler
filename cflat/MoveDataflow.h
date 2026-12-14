// Move-state dataflow analyzer (Stage 2: owns the loop-carried use-after-move diagnostic).
//
// Runs the Rust-style MaybeInitialized (MAY / union) fixpoint over the LLVM CFG
// that the code-gen walker already emits. Move-events (kills / gens / uses) are
// recorded by LLVMBackend in emission order, each tagged with the llvm::BasicBlock
// it was emitted into. This solver replays them per-block against a solved IN-state
// and collects any USE of a maybe-moved move-path as a Divergence.
//
// LLVMBackend::RunMoveDataflow turns the earliest divergence into a real LogError.
// The inline linear checker still owns straight-line + if/else and aborts before this.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>       // llvm::predecessors
#include <llvm/IR/Function.h>
#include <llvm/IR/InstrTypes.h>   // llvm::CallBase
#include <llvm/IR/Instructions.h>  // llvm::ReturnInst
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/Analysis/AliasAnalysis.h>  // llvm::isIdentifiedObject
#include <llvm/Analysis/CaptureTracking.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/ValueHandle.h>
#include <optional>
#include <deque>
#include <climits>

#include "ColdField.h"
#include "LlvmHelpers.h"   // cflat_llvm::GetTerminatorOrNull

namespace movedf
{
    // A movepath is a whole binding or a field/index path below one. Only constant indexes are
    // represented; runtime-index moves do not add field-path state.
    enum class EventKind
    {
        KillWhole,        // insert "name"
        KillField,        // insert "name.field"
        GenReviveWhole,   // erase "name" (leave "name.*")
        GenReviveField,   // erase "name.field"
        GenBind,          // erase "name" AND all "name.*" (fresh binding)
        Use,              // check-only, no state change
        Clobber,          // analysis-only: a call or store that may re-initialize a tracked field path
    };

    // What few events carry: how a pointer local was read or stored through.
    struct EventVia
    {
        // Use only: a whole read of a pointer local into an alias local (`ip`), dropped when this
        // load of it only feeds dereferences - each of those notes the bytes it reads itself.
        llvm::WeakVH pointerRead;
        // Alias-origin read or store through a pointer local, resolved once the body is complete
        // (LLVMBackend::ResolveAliasOriginVias): [lo, hi) of the place `slot` holds.
        llvm::WeakVH slot;
        llvm::WeakVH point;
        bool inclusive = false;
        bool whole = false;
        int line = 0;
        int64_t lo = 0;
        int64_t hi = 0;
        std::string display;
        // Names of the binding's root locals (index-aligned with its Roots), taken while in scope.
        std::vector<std::string> origins;
    };

    struct Event
    {
        llvm::BasicBlock* block = nullptr;
        EventKind kind = EventKind::Use;
        std::string name;
        std::string field;
        int line = 0;
        int col = 0;
        // Instruction before the insert point when recorded (null = block start); only compared.
        const llvm::Instruction* anchor = nullptr;
        // KillField whose path another name may re-initialize (see FieldMoveClobbered): `root` is
        // the binding's storage; a `direct` struct value local counts only once its address is captured.
        bool clobberable = false;
        bool direct = false;
        bool anchored = false;
        const llvm::Value* root = nullptr;
        // Address of the moved field slot: writes at a known offset off the same base re-initialize
        // only when they cover it. Weak: the slot may be erased before the query.
        llvm::WeakVH movedAddress;
        // Clobber only: the tracked field keys (FieldKey) this instruction may re-initialize.
        ColdField<std::vector<std::string>> clobberKeys;
        // Use only: no inline checker owns this path, so a straight-line divergence reports too.
        bool reportLinear = false;
        ColdField<EventVia> via;
    };

    /*
     * Whether `inst` may re-initialize a field path through some other name: every call except
     * intrinsics and read-only callees, a memcpy / memmove, an atomic, and a store of a non-null
     * pointer or aggregate. `dest` is the written address (null = may write anywhere). Shared by
     * the move-sink check below and nulldf::InterleaveIndirectClobbers.
     */
    inline bool MayReinitialize(const llvm::Instruction& inst, const llvm::Value*& dest)
    {
        dest = nullptr;
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst))
        {
            if (auto* transfer = llvm::dyn_cast<llvm::MemTransferInst>(call))
            {
                dest = transfer->getRawDest();
                return true;
            }
            if (llvm::isa<llvm::IntrinsicInst>(call)) return false;
            return !call->onlyReadsMemory();
        }
        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
        {
            const llvm::Value* v = store->getValueOperand();
            if (!v->getType()->isPointerTy() && !v->getType()->isAggregateType()) return false;
            if (auto* c = llvm::dyn_cast<llvm::Constant>(v); c != nullptr && c->isNullValue())
                return false;
            dest = store->getPointerOperand();
            return true;
        }
        return llvm::isa<llvm::AtomicRMWInst>(inst) || llvm::isa<llvm::AtomicCmpXchgInst>(inst);
    }

    /*
     * Move-sink clobber rule: MayReinitialize narrowed by pointer provenance. An instruction
     * re-initializes a tracked path only by writing through a pointer that may reach its root -
     * a store / memcpy destination or a call's pointer (or aggregate) argument. Never such a
     * pointer: a fresh call result, a constant, and a local whose address is never stored; so a
     * call with none of the others (`touch()`, `new P()`) keeps the mark. A `direct` root is a
     * struct value local: another local reaches it only once its own address was stored.
     * When the write and the moved slot resolve to one base at constant offsets, the write must
     * cover the slot (a store's bytes, a call argument's pointee), so a sibling field or element
     * never revives it.
     */
    class ReachQuery
    {
    public:
        ReachQuery(const llvm::Value* root, bool direct, const llvm::Value* moved)
            : root_(root), direct_(direct), movedValue_(moved) {}

        bool Clobbers(const llvm::Instruction& inst)
        {
            const llvm::Value* dest = nullptr;
            if (!MayReinitialize(inst, dest)) return false;
            const llvm::DataLayout& dl = inst.getModule()->getDataLayout();
            if (!movedResolved_)
            {
                movedResolved_ = true;
                if (movedValue_ != nullptr) moved_ = Resolve(dl, movedValue_, 0);
            }
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst); call != nullptr
                && !llvm::isa<llvm::MemTransferInst>(call))
            {
                for (const llvm::Use& arg : call->args())
                {
                    llvm::Type* type = arg->getType();
                    if (type->isAggregateType()) return true;
                    if (!type->isPointerTy()) continue;
                    // A direct root's own field address is an explicit `s.x` use: only `&s` counts.
                    if (direct_ && Strip(arg.get()) == root_)
                    {
                        if (arg.get() == root_) return true;  // not stripped: `&s.a.b` may fold to s
                        continue;
                    }
                    if (ExplicitPath(dl, arg.get())) continue;   // `a[k]` / `s.x`: a named use
                    if (std::optional<bool> covers = Covers(dl, arg.get(), Extent(dl, arg.get())))
                    {
                        if (*covers) return true;
                        continue;
                    }
                    if (MayReach(arg.get(), 0)) return true;
                }
                return false;
            }
            if (dest == nullptr) return true;
            if (direct_ && Strip(dest) == root_) return false;  // `s.x = ...`
            if (ExplicitPath(dl, dest)) return false;          // `a[k].x = ...`
            uint64_t size = UINT64_MAX;
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
                size = dl.getTypeStoreSize(store->getValueOperand()->getType()).getFixedValue();
            else if (auto* transfer = llvm::dyn_cast<llvm::MemTransferInst>(&inst))
                if (auto* length = llvm::dyn_cast<llvm::ConstantInt>(transfer->getLength()))
                    size = length->getZExtValue();
            if (std::optional<bool> covers = Covers(dl, dest, size)) return *covers;
            return MayReach(dest, 0);
        }

    private:
        static const llvm::Value* Strip(const llvm::Value* v) { return llvm::getUnderlyingObject(v); }

        // A pointer as a base plus a constant byte offset. A load from an unaliased local slot
        // whose non-null stores all resolve alike is looked through; else the load is the base.
        struct Location { const llvm::Value* base = nullptr; int64_t offset = 0; };

        std::optional<Location> Resolve(const llvm::DataLayout& dl, const llvm::Value* v, int depth)
        {
            if (depth > 4 || v == nullptr || !v->getType()->isPointerTy()) return std::nullopt;
            llvm::APInt offset(dl.getIndexTypeSizeInBits(v->getType()), 0);
            const llvm::Value* base = v->stripAndAccumulateConstantOffsets(dl, offset, true);
            Location location{ base, offset.getSExtValue() };
            auto* load = llvm::dyn_cast<llvm::LoadInst>(base);
            auto* slot = load != nullptr
                ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()->stripPointerCasts()) : nullptr;
            std::vector<const llvm::Value*> values;
            if (slot == nullptr || AddressStored(slot) || !StoredValues(slot, values)) return location;
            std::optional<Location> common;
            for (const llvm::Value* value : values)
            {
                if (llvm::isa<llvm::ConstantPointerNull>(value)) continue;
                std::optional<Location> stored = Resolve(dl, value, depth + 1);
                if (!stored || (common && !SameLocation(*common, *stored))) return location;
                common = stored;
            }
            if (!common) return location;
            return Location{ common->base, common->offset + location.offset };
        }

        // Equal bases; two loads of one slot count as one base (a rebind is a root write itself).
        static bool SameBase(const llvm::Value* a, const llvm::Value* b)
        {
            if (a == b) return true;
            auto* la = llvm::dyn_cast<llvm::LoadInst>(a);
            auto* lb = llvm::dyn_cast<llvm::LoadInst>(b);
            return la != nullptr && lb != nullptr
                && la->getPointerOperand()->stripPointerCasts() == lb->getPointerOperand()->stripPointerCasts();
        }
        static bool SameLocation(const Location& a, const Location& b)
        {
            return SameBase(a.base, b.base) && a.offset == b.offset;
        }

        // A constant path off the root binding itself (`a[k].x`, not `a`): a named use the inline
        // checker revives or refuses by its own path key.
        bool ExplicitPath(const llvm::DataLayout& dl, const llvm::Value* v) const
        {
            if (v == root_ || !v->getType()->isPointerTy()) return false;
            llvm::APInt offset(dl.getIndexTypeSizeInBits(v->getType()), 0);
            return v->stripAndAccumulateConstantOffsets(dl, offset, true) == root_;
        }

        // Bytes a call may write through `arg`: its GEP element or alloca, else unbounded.
        static uint64_t Extent(const llvm::DataLayout& dl, const llvm::Value* arg)
        {
            const llvm::Value* v = arg;   // not stripPointerCasts: it folds `&a[0].p` to `a`
            llvm::Type* type = nullptr;
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(v)) type = gep->getResultElementType();
            else if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(v); slot != nullptr && !slot->isArrayAllocation())
                type = slot->getAllocatedType();
            return type != nullptr && type->isSized() ? dl.getTypeAllocSize(type).getFixedValue() : UINT64_MAX;
        }

        // Whether a write of `size` bytes at `p` covers the moved slot; false when the two resolve
        // to different objects (`p2 = &s2`), nullopt when undecided (provenance decides).
        std::optional<bool> Covers(const llvm::DataLayout& dl, const llvm::Value* p, uint64_t size)
        {
            if (!moved_) return std::nullopt;
            std::optional<Location> at = Resolve(dl, p, 0);
            if (!at) return std::nullopt;
            if (!SameBase(at->base, moved_->base))
            {
                // Two distinct identified objects (local, global, `b[i]` of another array) never alias;
                // a write into the root binding's own slot (rebind `ps = &s2`) is never "other".
                const llvm::Value* object = llvm::getUnderlyingObject(at->base);
                const llvm::Value* movedObject = llvm::getUnderlyingObject(moved_->base);
                if (object != movedObject && llvm::isIdentifiedObject(object)
                    && llvm::isIdentifiedObject(movedObject) && Strip(p) != root_)
                    return false;
                return std::nullopt;
            }
            if (at->offset > moved_->offset) return false;
            const uint64_t gap = uint64_t(moved_->offset - at->offset);
            return size == UINT64_MAX || gap < size;
        }

        // Whether `slot`'s address (or a pointer into it) is ever written to memory or leaves
        // through anything but a load, a store destination, a comparison or a call argument.
        bool AddressStored(const llvm::AllocaInst* slot)
        {
            auto [memo, fresh] = stored_.try_emplace(slot, false);
            if (!fresh) return memo->second;
            std::vector<const llvm::Value*> work{ slot };
            std::unordered_set<const llvm::Value*> seen{ slot };
            bool result = false;
            while (!work.empty() && !result)
            {
                const llvm::Value* cur = work.back();
                work.pop_back();
                for (const llvm::User* user : cur->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::ICmpInst>(user)
                        || llvm::isa<llvm::CallBase>(user))
                        continue;
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    {
                        if (store->getValueOperand() == cur) { result = true; break; }
                        continue;
                    }
                    if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user))
                    {
                        if (seen.insert(user).second) work.push_back(user);
                        continue;
                    }
                    result = true;
                    break;
                }
            }
            return stored_[slot] = result;
        }

        // The values stored into an unaliased local slot; false when another writer may exist.
        bool StoredValues(const llvm::AllocaInst* slot, std::vector<const llvm::Value*>& out)
        {
            std::vector<const llvm::Value*> work{ slot };
            std::unordered_set<const llvm::Value*> seen{ slot };
            while (!work.empty())
            {
                const llvm::Value* cur = work.back();
                work.pop_back();
                for (const llvm::User* user : cur->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::ICmpInst>(user)) continue;
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    {
                        if (store->getPointerOperand() == cur) out.push_back(store->getValueOperand());
                        continue;
                    }
                    if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user))
                    {
                        if (seen.insert(user).second) work.push_back(user);
                        continue;
                    }
                    if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                        intrinsic != nullptr && !llvm::isa<llvm::MemTransferInst>(intrinsic))
                        continue;   // lifetime markers, memset
                    return false;
                }
            }
            return true;
        }

        bool MayReach(const llvm::Value* v, int depth)
        {
            if (depth > 4) return true;
            const llvm::Value* obj = Strip(v);
            if (obj == root_ || llvm::isa<llvm::GlobalValue>(obj)) return true;
            if (llvm::isa<llvm::Constant>(obj) || llvm::isa<llvm::CallBase>(obj)) return false;
            if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(obj))
            {
                if (!direct_) return AddressStored(slot);
                auto* rootSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(root_);
                return rootSlot == nullptr || AddressStored(rootSlot);
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(obj))
            {
                const llvm::Value* from = Strip(load->getPointerOperand());
                if (from == root_) return true;
                auto* slot = llvm::dyn_cast<llvm::AllocaInst>(from);
                if (slot == nullptr || AddressStored(slot)) return true;
                std::vector<const llvm::Value*> values;
                if (!StoredValues(slot, values)) return true;
                for (const llvm::Value* value : values)
                    if (MayReach(value, depth + 1)) return true;
                return false;
            }
            return true;
        }

        const llvm::Value* root_;
        bool direct_;
        const llvm::Value* movedValue_;
        bool movedResolved_ = false;
        std::optional<Location> moved_;
        std::unordered_map<const llvm::AllocaInst*, bool> stored_;
    };

    /*
     * Inline (codegen-time) half of the move-sink clobber rule: true when every path from the
     * kill's anchor to the insert point `at` (in `at`'s block) passes an instruction `clobbers`
     * accepts. Forward edges only, like the inline checker; a kill whose block is not reached
     * backwards from `at`, or an anchor that is no longer in its block, stays live.
     */
    template <typename Clobbers>
    inline bool ClobberedOnEveryPath(const Event& kill, llvm::BasicBlock* atBlock,
                                     llvm::BasicBlock::iterator at, Clobbers&& clobbers)
    {
        if (kill.block == nullptr || atBlock == nullptr) return false;
        // Clobber in [from, to) of bb; from = after `anchor` (null = block start).
        auto anchorIt = [&](llvm::BasicBlock* bb, const llvm::Instruction* anchor, bool& found) {
            found = anchor == nullptr;
            if (anchor == nullptr) return bb->begin();
            for (auto it = bb->begin(); it != bb->end(); ++it)
                if (&*it == anchor) { found = true; return std::next(it); }
            return bb->end();
        };
        auto anyIn = [&](llvm::BasicBlock::iterator from, llvm::BasicBlock::iterator to) {
            for (auto it = from; it != to; ++it)
                if (clobbers(*it)) return true;
            return false;
        };
        bool found = false;
        auto from = anchorIt(kill.block, kill.anchor, found);
        if (!found) return false;
        if (kill.block == atBlock)
        {
            for (auto it = from; it != at; ++it)
            {
                if (it == atBlock->end()) return false;  // anchor after the insert point
                if (clobbers(*it)) return true;
            }
            return false;
        }
        if (anyIn(atBlock->begin(), at)) return true;
        // Backwards from `at`: a clobber-free path from the kill keeps it live; so does a kill
        // block that is not reached at all (the mark came from somewhere this walk cannot see).
        auto walk = [&](bool blockAtClobbers) {
            std::unordered_set<llvm::BasicBlock*> visited{ atBlock };
            std::vector<llvm::BasicBlock*> work(llvm::pred_begin(atBlock), llvm::pred_end(atBlock));
            while (!work.empty())
            {
                llvm::BasicBlock* bb = work.back();
                work.pop_back();
                if (!visited.insert(bb).second) continue;
                if (bb == kill.block)
                {
                    if (!blockAtClobbers || !anyIn(from, bb->end())) return true;
                    continue;
                }
                if (blockAtClobbers && anyIn(bb->begin(), bb->end())) continue;
                for (llvm::BasicBlock* pred : llvm::predecessors(bb)) work.push_back(pred);
            }
            return false;
        };
        return !walk(true) && walk(false);
    }

    struct Divergence
    {
        std::string path;
        int line = 0;
        int col = 0;
    };

    // Maybe-moved lattice element: whole-binding keys plus encoded field paths.
    using MovedSet = std::unordered_set<std::string>;

    /*
     * The dataflow's per-block lattice element: the same string keys as MovedSet, interned per
     * AnalyzeFunction and kept as sorted ids. A huge function holds one per block twice over.
     */
    class KeyPool
    {
    public:
        uint32_t Intern(const std::string& key)
        {
            auto [it, inserted] = ids_.try_emplace(key, static_cast<uint32_t>(names_.size()));
            const uint32_t id = it->second;
            if (inserted)
            {
                names_.push_back(&it->first);
                revived_.push_back(kNotRevived);
                if (!key.empty() && key[0] == '!') InternRevived(id, key);
            }
            return id;
        }
        int64_t Find(const std::string& key) const
        {
            auto it = ids_.find(key);
            return it == ids_.end() ? -1 : static_cast<int64_t>(it->second);
        }
        const std::string& Name(uint32_t id) const { return *names_[id]; }
        // What makes a re-initialized path moved again: its binding, or the path itself.
        struct RevivedPath
        {
            std::string Name, Field;
            uint32_t NameId = 0, PathId = 0;
            bool IsField = false;
        };
        bool IsRevived(uint32_t id) const { return revived_[id] != kNotRevived; }   // a RevivedFieldKey ("!name...")
        const RevivedPath& Revived(uint32_t id) const { return paths_[revived_[id]]; }
        static KeyPool*& Current()
        {
            thread_local KeyPool* current = nullptr;
            return current;
        }
        static KeyPool& Active()
        {
            thread_local KeyPool fallback;
            return Current() != nullptr ? *Current() : fallback;
        }
    private:
        static constexpr uint32_t kNotRevived = UINT32_MAX;
        void InternRevived(uint32_t id, const std::string& key)
        {
            RevivedPath path;
            if (const size_t separator = key.find('\x1f', 1); separator != std::string::npos)
            {
                path.IsField = true;
                path.Name = key.substr(1, separator - 1);
                path.Field = key.substr(separator + 1);
                const std::string whole = key.substr(1);
                path.NameId = Intern(path.Name);
                path.PathId = Intern(whole);
            }
            revived_[id] = static_cast<uint32_t>(paths_.size());
            paths_.push_back(std::move(path));
        }
        std::unordered_map<std::string, uint32_t> ids_;
        std::vector<const std::string*> names_;
        std::vector<uint32_t> revived_;     // index into paths_, or kNotRevived
        std::vector<RevivedPath> paths_;
    };

    // Installs a fresh pool for one function's analysis.
    struct KeyPoolScope
    {
        KeyPool pool;
        KeyPool* previous;
        KeyPoolScope() : previous(KeyPool::Current()) { KeyPool::Current() = &pool; }
        ~KeyPoolScope() { KeyPool::Current() = previous; }
        KeyPoolScope(const KeyPoolScope&) = delete;
        KeyPoolScope& operator=(const KeyPoolScope&) = delete;
    };

    class FlowSet
    {
    public:
        class iterator
        {
        public:
            iterator(const FlowSet* set, size_t index) : set_(set), index_(index) {}
            const std::string& operator*() const
            { return KeyPool::Active().Name(set_->ids_[index_]); }
            const std::string* operator->() const { return &**this; }
            iterator& operator++() { ++index_; return *this; }
            bool operator==(const iterator& other) const { return index_ == other.index_; }
        private:
            friend class FlowSet;
            const FlowSet* set_;
            size_t index_;
        };
        iterator begin() const { return iterator(this, 0); }
        iterator end() const { return iterator(this, ids_.size()); }
        bool Contains(uint32_t id) const { return std::binary_search(ids_.begin(), ids_.end(), id); }
        size_t count(const std::string& key) const
        {
            const int64_t id = KeyPool::Active().Find(key);
            return id >= 0 && Contains(static_cast<uint32_t>(id)) ? 1 : 0;
        }
        void insert(const std::string& key)
        {
            const uint32_t id = KeyPool::Active().Intern(key);
            auto at = std::lower_bound(ids_.begin(), ids_.end(), id);
            if (at == ids_.end() || *at != id) ids_.insert(at, id);
        }
        void erase(const std::string& key)
        {
            const int64_t id = KeyPool::Active().Find(key);
            if (id < 0) return;
            auto at = std::lower_bound(ids_.begin(), ids_.end(), static_cast<uint32_t>(id));
            if (at != ids_.end() && *at == static_cast<uint32_t>(id)) ids_.erase(at);
        }
        iterator erase(iterator it)
        {
            ids_.erase(ids_.begin() + static_cast<std::ptrdiff_t>(it.index_));
            return iterator(this, it.index_);
        }
        bool operator==(const FlowSet& other) const { return ids_ == other.ids_; }
        bool empty() const { return ids_.empty(); }
        // Union by id: no key is hashed or compared as text.
        static FlowSet Union(const std::vector<const FlowSet*>& inputs)
        {
            FlowSet merged;
            for (const FlowSet* input : inputs)
            {
                if (input == nullptr || input->ids_.empty() || input->ids_ == merged.ids_) continue;
                if (merged.ids_.empty())
                {
                    merged.ids_ = input->ids_;
                    continue;
                }
                std::vector<uint32_t> joined;
                joined.reserve(merged.ids_.size() + input->ids_.size());
                std::ranges::set_union(merged.ids_, input->ids_, std::back_inserter(joined));
                merged.ids_ = std::move(joined);
            }
            return merged;
        }
        // Drops the revived keys `live` rejects, asked in key order.
        template <typename Live> void FilterRevived(Live&& live)
        {
            const KeyPool& pool = KeyPool::Active();
            std::erase_if(ids_, [&](uint32_t id) { return pool.IsRevived(id) && !live(pool.Revived(id)); });
        }
    private:
        std::vector<uint32_t> ids_;
    };

    inline bool IsFieldPathMoved(const MovedSet& s, const std::string& field)
    {
        return !field.empty() && s.count(field) != 0;
    }

    inline void MarkFieldPathMoved(MovedSet& s, const std::string& field)
    {
        if (field.empty()) return;
        s.erase("!" + field);
        s.insert(field);
    }

    inline void ReviveFieldPath(MovedSet& s, const std::string& field)
    {
        if (field.empty()) return;
        s.erase(field);
        s.insert("!" + field);
    }

    inline MovedSet MergeFieldPaths(const MovedSet& left, const MovedSet& right)
    {
        MovedSet merged;
        for (const auto& path : left) if (path.empty() || path[0] != '!') merged.insert(path);
        for (const auto& path : right) if (path.empty() || path[0] != '!') merged.insert(path);
        MovedSet candidates;
        for (const auto& path : left) if (!path.empty() && path[0] == '!') candidates.insert(path);
        for (const auto& path : right) if (!path.empty() && path[0] == '!') candidates.insert(path);
        for (const auto& candidate : candidates)
        {
            const std::string path = candidate.substr(1);
            if (!IsFieldPathMoved(left, path) && !IsFieldPathMoved(right, path))
                merged.insert(candidate);
        }
        return merged;
    }

    inline std::string FieldKey(const std::string& name, const std::string& field)
    { return name + '\x1f' + field; }

    inline std::string RevivedFieldKey(const std::string& name, const std::string& field)
    { return '!' + name + '\x1f' + field; }

    // A byte-range field "@lo:hi" (alias-origin kills and reads, LLVMBackend::NoteAliasOriginRead)
    // names bytes [lo, hi) of the binding; two ranges meet when they overlap.
    inline bool ParseByteRangeField(const std::string& field, uint64_t& lo, uint64_t& hi)
    {
        if (field.size() < 4 || field[0] != '@' || field.find('|') != std::string::npos) return false;
        const size_t colon = field.find(':');
        if (colon == std::string::npos) return false;
        lo = std::strtoull(field.c_str() + 1, nullptr, 10);
        hi = std::strtoull(field.c_str() + colon + 1, nullptr, 10);
        return lo < hi;
    }

    // A read or kill field may name several byte ranges "@lo:hi|@lo:hi" (one per reaching place).
    inline std::vector<std::string> SplitByteRangeField(const std::string& field)
    {
        std::vector<std::string> parts;
        for (size_t start = 0; !field.empty() && start <= field.size();)
        {
            const size_t bar = field.find('|', start);
            parts.push_back(field.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
            if (bar == std::string::npos) break;
            start = bar + 1;
        }
        return parts;
    }

    inline bool IsPathMoved(const FlowSet& s, const std::string& name, const std::string& field)
    {
        if (s.count(name)) return true;
        if (field.empty()) return false;
        if (s.count(FieldKey(name, field)) != 0) return true;
        // A read may name several byte ranges, one per reaching place: "@lo:hi|@lo:hi".
        const std::string prefix = name + '\x1f';
        for (size_t start = 0; start <= field.size();)
        {
            const size_t bar = field.find('|', start);
            const std::string part = field.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
            uint64_t lo = 0, hi = 0;
            if (ParseByteRangeField(part, lo, hi))
                for (const std::string& key : s)
                {
                    uint64_t klo = 0, khi = 0;
                    if (key.compare(0, prefix.size(), prefix) == 0
                        && ParseByteRangeField(key.substr(prefix.size()), klo, khi) && klo < hi && lo < khi)
                        return true;
                }
            if (bar == std::string::npos) break;
            start = bar + 1;
        }
        return false;
    }

    // Positive field keys union at joins. Re-init exemptions survive only if the path is live on
    // every incoming edge, matching T266/T277's conservative maybe-moved merge.
    inline FlowSet MergeFlowSets(const std::vector<const FlowSet*>& inputs)
    {
        FlowSet merged = FlowSet::Union(inputs);
        merged.FilterRevived([&](const KeyPool::RevivedPath& path) {
            return path.IsField && std::ranges::none_of(inputs, [&](const FlowSet* input) {
                if (input == nullptr) return false;
                if (input->Contains(path.NameId)) return true;
                if (path.Field.empty()) return false;
                // Only byte ranges need the text: they meet when they overlap.
                return input->Contains(path.PathId)
                    || (path.Field.find('@') != std::string::npos && IsPathMoved(*input, path.Name, path.Field));
            });
        });
        return merged;
    }

    inline std::string DisplayPath(const std::string& name, const std::string& field)
    {
        if (field.empty()) return name;
        return field.front() == '[' ? name + field : name + "." + field;
    }

    // USE-check rule (mirrors LLVMBackend::MovedUseSubject): a whole binding move poisons
    // everything below it, while field/index paths compare exact and dynamic index components.
    // Apply one event's gen/kill to the running set (Use is a no-op).
    inline void ApplyEvent(FlowSet& s, const Event& e)
    {
        switch (e.kind)
        {
        case EventKind::KillWhole:
            s.insert(e.name);
            break;
        case EventKind::KillField:
            // One key per byte range: an alias store kills each reaching place's span, never the gap between.
            for (const std::string& part : SplitByteRangeField(e.field))
            {
                s.insert(FieldKey(e.name, part));
                s.erase(RevivedFieldKey(e.name, part));
            }
            break;
        case EventKind::GenReviveWhole:
            s.erase(e.name);
            break;
        case EventKind::GenReviveField:
            if (!e.field.empty())
            {
                s.erase(FieldKey(e.name, e.field));
                s.insert(RevivedFieldKey(e.name, e.field));
            }
            break;
        case EventKind::GenBind:
        {
            // Fresh binding clears the whole var and every field subpath.
            s.erase(e.name);
            const std::string prefix = e.name + '\x1f';
            const std::string revivedPrefix = "!" + prefix;
            for (auto it = s.begin(); it != s.end(); )
            {
                if (it->compare(0, prefix.size(), prefix) == 0
                    || it->compare(0, revivedPrefix.size(), revivedPrefix) == 0)
                    it = s.erase(it);
                else
                    ++it;
            }
            break;
        }
        case EventKind::Use:
        case EventKind::Clobber:
            break;
        }
    }

    // Reverse-post-order index for F's reachable blocks (entry first). An edge u->v with
    // rpo[v] <= rpo[u] is a retreating (back) edge - the loop signal we key on.
    inline std::unordered_map<llvm::BasicBlock*, int> ComputeRpoIndex(llvm::Function* F)
    {
        std::vector<llvm::BasicBlock*> post;
        std::unordered_set<llvm::BasicBlock*> visited;
        // Iterative post-order DFS from entry (stack of block + child-iteration cursor).
        std::vector<std::pair<llvm::BasicBlock*, llvm::succ_iterator>> stack;
        llvm::BasicBlock* entry = &F->getEntryBlock();
        visited.insert(entry);
        stack.push_back({ entry, llvm::succ_begin(entry) });
        while (!stack.empty())
        {
            auto& [bb, it] = stack.back();
            if (it == llvm::succ_end(bb)) { post.push_back(bb); stack.pop_back(); continue; }
            llvm::BasicBlock* succ = *it; ++it;
            if (visited.insert(succ).second)
                stack.push_back({ succ, llvm::succ_begin(succ) });
        }
        std::unordered_map<llvm::BasicBlock*, int> rpo;
        int idx = 0;
        for (auto rit = post.rbegin(); rit != post.rend(); ++rit)
            rpo[*rit] = idx++;
        return rpo;
    }

    // Forward MAY/union fixpoint over F's CFG using its recorded events, then replay each
    // block against its solved IN-state and collect USE events whose path is maybe-moved
    // ONLY via a loop back-edge. A use that is already maybe-moved in a purely forward
    // (acyclic, no back-edge) pass mirrors what the inline linear checker owns, so it is
    // NOT reported here - only loop-carried uses the inline checker misses are.
    inline std::vector<Divergence> AnalyzeFunction(llvm::Function* F, const std::vector<Event>& events)
    {
        std::vector<Divergence> out;
        if (!F || F->isDeclaration() || F->empty()) return out;
        KeyPoolScope keyPool;

        // Only a Use is ever reported and every key belongs to one name: events on a name no Use
        // asks about cannot change the answer.
        std::unordered_set<std::string_view> usedNames;
        for (const auto& e : events)
            if (e.kind == EventKind::Use) usedNames.insert(e.name);
        if (usedNames.empty()) return out;

        // Group events by block, preserving emission (walk) order within each block.
        std::unordered_map<llvm::BasicBlock*, std::vector<const Event*>> byBlock;
        bool anyKill = false;
        for (const auto& e : events)
            if (e.block && e.block->getParent() == F && usedNames.contains(e.name))
            {
                byBlock[e.block].push_back(&e);
                anyKill |= e.kind == EventKind::KillWhole || e.kind == EventKind::KillField;
            }
        if (!anyKill) return out;

        /*
         * Move-sink clobber rule (MayReinitialize): a field key whose every kill is tracked
         * (Event::clobberable) is erased by a later call or store that may reach its root.
         * Clobbers are placed among each block's events by anchor, as nulldf places them; a key
         * with an untracked kill, an erased anchor, or kills disagreeing on the root keeps the
         * plain gen/kill meaning.
         */
        struct TrackedKey { const llvm::Value* root; bool direct; const llvm::Value* moved; bool ok; };
        std::unordered_map<std::string, TrackedKey> tracked;
        for (const auto& [bb, list] : byBlock)
            for (const Event* e : list)
                if (e->kind == EventKind::KillField && !e->field.empty())
                {
                    const bool ok = e->clobberable && e->anchored;
                    for (const std::string& part : SplitByteRangeField(e->field))
                    {
                        auto [it, fresh] = tracked.try_emplace(FieldKey(e->name, part),
                                                               TrackedKey{ e->root, e->direct, e->movedAddress, ok });
                        if (!fresh && (!ok || it->second.root != e->root || it->second.direct != e->direct
                                    || it->second.moved != e->movedAddress))
                            it->second.ok = false;
                    }
                }
        std::erase_if(tracked, [](const auto& entry) { return !entry.second.ok; });
        std::unordered_map<std::string, ReachQuery> queries;
        for (const auto& [key, t] : tracked) queries.emplace(key, ReachQuery(t.root, t.direct, t.moved));
        std::deque<Event> clobbers;
        if (!tracked.empty())
            for (llvm::BasicBlock& BB : *F)
            {
                std::unordered_map<const llvm::Instruction*, int> index;
                int n = 0;
                for (const llvm::Instruction& inst : BB) index[&inst] = n++;
                std::vector<std::pair<int, const Event*>> placed;
                if (auto listIt = byBlock.find(&BB); listIt != byBlock.end())
                {
                    // Position = index of the anchor; an event runs before every instruction after it.
                    int running = -1;
                    for (const Event* e : listIt->second)
                    {
                        int pos = -1;
                        if (e->anchor != nullptr)
                        {
                            auto it = index.find(e->anchor);
                            pos = it == index.end() ? INT_MIN : it->second;
                        }
                        if (pos == INT_MIN)
                        {
                            if (e->kind == EventKind::KillField)
                                for (const std::string& part : SplitByteRangeField(e->field))
                                    tracked.erase(FieldKey(e->name, part));
                            pos = running;
                        }
                        running = std::max(running, pos);
                        placed.push_back({ running, e });
                    }
                }
                std::vector<const Event*> merged;
                size_t next = 0;
                n = 0;
                for (const llvm::Instruction& inst : BB)
                {
                    while (next < placed.size() && placed[next].first < n) merged.push_back(placed[next++].second);
                    Event c;
                    for (auto& [key, query] : queries)
                        if (tracked.count(key) && query.Clobbers(inst)) c.clobberKeys.push_back(key);
                    if (!c.clobberKeys.empty())
                    {
                        c.block = &BB;
                        c.kind = EventKind::Clobber;
                        clobbers.push_back(std::move(c));
                        merged.push_back(&clobbers.back());
                    }
                    n++;
                }
                while (next < placed.size()) merged.push_back(placed[next++].second);
                if (!merged.empty()) byBlock[&BB] = std::move(merged);
            }
        auto apply = [&](FlowSet& s, const Event& e) {
            if (e.kind != EventKind::Clobber) { ApplyEvent(s, e); return; }
            for (const std::string& key : e.clobberKeys.get())
                if (tracked.count(key)) s.erase(key);
        };

        // Analyze ONLY entry-reachable blocks. Unreachable blocks left by an aborted
        // scoped-block expect_error carry stale moved-state that must not leak into a use.
        std::unordered_map<llvm::BasicBlock*, int> rpo = ComputeRpoIndex(F);

        // Dense RPO-indexed CFG (entry = 0): reachable predecessors, successors, events.
        const int n = (int)rpo.size();
        std::vector<llvm::BasicBlock*> order(n);
        for (const auto& [bb, idx] : rpo) order[idx] = bb;  // order-free: indexed by rpo number
        std::vector<std::vector<int>> preds(n), succs(n);
        std::vector<const std::vector<const Event*>*> blockEvents(n, nullptr);
        for (int i = 0; i < n; ++i)
        {
            for (llvm::BasicBlock* pred : llvm::predecessors(order[i]))
                if (auto it = rpo.find(pred); it != rpo.end())
                {
                    preds[i].push_back(it->second);
                    succs[it->second].push_back(i);
                }
            if (auto it = byBlock.find(order[i]); it != byBlock.end())
                blockEvents[i] = &it->second;
        }

        auto transfer = [&](int i, FlowSet& s) {
            if (blockEvents[i])
                for (const Event* e : *blockEvents[i])
                    apply(s, *e);
        };

        // Least fixpoint of a monotone gen/kill union problem, so visit order cannot change the
        // result. RPO sweeps recompute only blocks whose predecessor OUT changed (depth+2 sweeps).
        std::vector<FlowSet> blockOut(n);
        std::vector<char> dirty(n, 1);
        bool anyDirty = true;
        while (anyDirty)
        {
            anyDirty = false;
            for (int i = 0; i < n; ++i)
            {
                if (!dirty[i]) continue;
                dirty[i] = 0;
                std::vector<const FlowSet*> incoming;
                if (i != 0)
                    for (int p : preds[i])
                        incoming.push_back(&blockOut[p]);
                FlowSet result = MergeFlowSets(incoming);
                transfer(i, result);
                if (result != blockOut[i])
                {
                    blockOut[i] = std::move(result);
                    for (int s : succs[i])
                    {
                        dirty[s] = 1;
                        if (s <= i) anyDirty = true;   // retreating edge: needs another sweep
                    }
                }
            }
        }

        auto incomingOf = [&](int i) {
            std::vector<const FlowSet*> incoming;
            if (i != 0)
                for (int p : preds[i]) incoming.push_back(&blockOut[p]);
            return incoming;
        };
        // No maybe-moved use in the fixpoint: nothing to report, whatever the acyclic view says.
        bool anyMovedUse = false;
        for (int i = 0; i < n && !anyMovedUse; ++i)
        {
            if (!blockEvents[i]) continue;
            FlowSet running = MergeFlowSets(incomingOf(i));
            for (const Event* e : *blockEvents[i])
            {
                if (e->kind != EventKind::Use) apply(running, *e);
                else if (IsPathMoved(running, e->name, e->field)) { anyMovedUse = true; break; }
            }
        }
        if (!anyMovedUse) return out;

        // Acyclic OUT: single pass in RPO taking only FORWARD-edge predecessors (rpo<current).
        // This reproduces the inline checker's linear + if/else merge view (no back-edges).
        std::vector<FlowSet> acyclicOut(n);
        for (int i = 0; i < n; ++i)
        {
            std::vector<const FlowSet*> incoming;
            for (int p : preds[i])
                if (p < i)
                    incoming.push_back(&acyclicOut[p]);
            FlowSet result = MergeFlowSets(incoming);
            transfer(i, result);
            acyclicOut[i] = std::move(result);
        }

        // Diagnose: replay each block's events against BOTH its fixpoint IN and its acyclic IN.
        // Report a use maybe-moved in the fixpoint but NOT in the acyclic (linear) view.
        std::unordered_set<std::string> seen; // dedup identical path+location report keys
        for (auto& BB : *F)
        {
            auto rit = rpo.find(&BB);
            if (rit == rpo.end()) continue;
            const int i = rit->second;
            if (!blockEvents[i]) continue;
            std::vector<const FlowSet*> incoming, acyclicIncoming;
            if (i != 0)
                for (int p : preds[i])
                {
                    incoming.push_back(&blockOut[p]);
                    if (p < i)
                        acyclicIncoming.push_back(&acyclicOut[p]);
                }
            FlowSet running = MergeFlowSets(incoming);
            FlowSet acyclicRunning = MergeFlowSets(acyclicIncoming);

            for (const Event* e : *blockEvents[i])
            {
                if (e->kind == EventKind::Use)
                {
                    bool movedFix = IsPathMoved(running, e->name, e->field);
                    bool movedLinear = IsPathMoved(acyclicRunning, e->name, e->field);
                    if (movedFix && (!movedLinear || e->reportLinear))
                    {
                        std::string path = DisplayPath(e->name, e->field);
                        // One source site can be tapped by two USE sites (load + call-arg);
                        // report each distinct path+location once.
                        if (seen.insert(path + ":" + std::to_string(e->line) + ":" +
                                        std::to_string(e->col)).second)
                            out.push_back({ path, e->line, e->col });
                    }
                }
                else
                {
                    apply(running, *e);
                    apply(acyclicRunning, *e);
                }
            }
        }

        return out;
    }
}


// Explicit-move null-state analysis: the cross-block half of the "dereference of moved variable"
// diagnostic. Deliberately a SEPARATE event stream from movedf above, because an explicitly
// moved-out local stays legally readable-as-null by design, so its dereferences must not join
// movedf's plain-read Use stream.
//
// The reporting rule uses CONTROL-DEPENDENCE CONTAINMENT for explicit moves:
//
//   report a dereference of x at block D, witnessed by a move of x at block M, only when
//   CD*(D) is a SUBSET of CD*(M) - that is, D is not guarded by any branch edge the move
//   was not already guarded by - and x is neither read, revived nor address-escaped on the
//   path from M to D.
//
// For explicit moves, any extra dereference control edge suppresses the report. Join-consumed
// field witnesses ignore extra edges whose condition does not read that field; a field-reading
// edge still suppresses the report because that condition can prove the field non-null.
//
// Explicit-move conditions use BRANCH EDGE IDENTITY. Identical conditions in separate `if`
// statements remain separate edges, so false negatives are the acceptable direction.
namespace nulldf
{
    enum class EventKind
    {
        SetNull,    // a consuming move leaves x null from here on this path
        ClearNull,  // fresh binding or reassignment - x is live again
        Escape,     // '&x' - the pointee may be rewritten through the escaped address
        Read,       // any NON-dereference read of x - the only way a guard can consult it
        Deref,      // '->' / '.' / '*' / '[]' on x (check-only)
        ClearFields,  // method call on struct path x - every field path under x may be re-initialized
        EscapeFields, // `alias` of struct x - its field paths can be rewritten through the alias
        Clobber,      // analysis-only: a call or store that may re-initialize an indirect path
    };

    struct Event
    {
        llvm::BasicBlock* block = nullptr;
        EventKind kind = EventKind::Deref;
        std::string name;
        int line = 0;
        int col = 0;
        bool pointeeMove = false;
        bool joinConsumed = false;
        llvm::Value* readStorage = nullptr;
        llvm::Value* readValue = nullptr;
        // Instruction before the insert point when recorded (null = block was empty); only ever
        // compared, never dereferenced, so an erased anchor just reads as an unknown position.
        const llvm::Instruction* anchor = nullptr;
        // SetNull of a field path another name may reach (pointer / param / this / static /
        // global / element root): killed by any later call or possibly-aliasing store.
        bool indirect = false;
        const llvm::Value* rootStorage = nullptr;
        // Struct locals the consuming statement stored into: an escaped one may be the source
        // itself (`s.p = move ps->p` with ps == &s), so the SetNull is then dropped.
        std::vector<std::string> destinationRoots;
    };

    struct Divergence
    {
        std::string name;
        int line = 0;
        int col = 0;
        bool pointeeMove = false;
    };

    // A control-dependence edge is the (branch block, chosen successor) pair.
    using CdEdge = std::pair<llvm::BasicBlock*, llvm::BasicBlock*>;

    // Kept sorted and unique by SortUnique so containment is a linear merge (see IsSubset).
    using CdSet = std::vector<CdEdge>;

    // Keep move origin with each witness so the dereference diagnostic names the moved object.
    struct WitnessSet
    {
        std::unordered_set<llvm::BasicBlock*> wholeMoves;
        std::unordered_set<llvm::BasicBlock*> pointeeMoves;
        std::unordered_set<llvm::BasicBlock*> joinConsumedMoves;
        bool operator==(const WitnessSet&) const = default;
    };
    using NullState = std::map<std::string, WitnessSet>;

    // Functions already proven to never return (see FunctionNeverReturns). A backend-side side
    // table rather than the LLVM 'noreturn' attribute on purpose: the attribute would also
    // license optimizations, a far wider blast radius than this diagnostic needs.
    using NoReturnSet = std::unordered_set<const llvm::Function*>;

    // Does this block terminate the program rather than fall through? An LLVM 'noreturn'
    // callee (or call site) is authoritative; then the proven set; then a name fallback,
    // because this compiler never sets the attribute on its own externs.
    inline bool BlockTerminatesProgram(llvm::BasicBlock* bb, const NoReturnSet* proven)
    {
        for (llvm::Instruction& inst : *bb)
        {
            auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if (call == nullptr) continue;
            if (call->doesNotReturn()) return true;
            llvm::Function* callee = call->getCalledFunction();
            if (callee == nullptr) continue;
            if (callee->doesNotReturn()) return true;
            if (proven != nullptr && proven->count(callee)) return true;
            llvm::StringRef n = callee->getName();
            if (n == "exit" || n == "abort" || n == "_Exit" || n == "quick_exit") return true;
        }
        return false;
    }

    // True when no 'ret' in F is reachable without first hitting a program-terminating call.
    // A terminating call always precedes its block's terminator, so a terminating block never
    // contributes a live return and its successors are not explored. Note this proves NEVER
    // returns, not "may not return": a conditionally-terminating helper
    // (`void dieIf(bool c) { if (c) exit(1); }`) has a live return and is correctly rejected.
    inline bool FunctionNeverReturns(llvm::Function* F, const NoReturnSet* proven)
    {
        if (!F || F->isDeclaration() || F->empty()) return false;
        std::unordered_set<llvm::BasicBlock*> seen;
        std::vector<llvm::BasicBlock*> work{ &F->getEntryBlock() };
        seen.insert(&F->getEntryBlock());
        while (!work.empty())
        {
            llvm::BasicBlock* bb = work.back();
            work.pop_back();
            auto* terminator = cflat_llvm::GetTerminatorOrNull(bb);
            if (terminator == nullptr) continue;
            if (BlockTerminatesProgram(bb, proven)) continue;
            if (llvm::isa<llvm::ReturnInst>(terminator)) return false;
            for (llvm::BasicBlock* s : llvm::successors(bb))
                if (seen.insert(s).second) work.push_back(s);
        }
        return true;
    }

    // Post-dominator sets over the reachable sub-CFG, by iterative intersection.
    //
    // Complexity is O(B^2) in blocks worst case (a block set per block), but the sets are only
    // as large as the nesting depth in practice and start from an implicit TOP (absent entry)
    // rather than a materialized all-blocks set. That is fine here only because AnalyzeFunction
    // bails on the 'haveSet' fast path first, so a function containing no explicit 'move' costs
    // nothing at all.
    //
    // Three shapes are treated as ends of the program rather than fall-throughs, so that
    // nothing spuriously post-dominates code they guard: a terminator with no successors, a
    // block that cannot reach any such terminator (an infinite loop), and a block that calls a
    // noreturn function (see BlockTerminatesProgram - `if (flag) { exit(1); } return x->v;`
    // must not leave the return post-dominating the branch).
    //
    // The post-dominators of a block are the block itself and everything above it in this tree,
    // whose root stands for the end of the program.
    class PostDominatorTree
    {
    public:
        static constexpr uint32_t kRoot = 0;

        PostDominatorTree(const std::vector<llvm::BasicBlock*>& blocks, const NoReturnSet* proven)
            : blocks_(blocks), parent_(blocks.size() + 1, kNone)
        {
            node_.reserve(blocks.size());
            for (uint32_t i = 0; i < blocks.size(); ++i) node_[blocks[i]] = i + 1;
            const uint32_t count = (uint32_t)parent_.size();

            // Edges of the reversed graph, as lists threaded through one array.
            std::vector<std::pair<uint32_t, uint32_t>> edges; // predecessor, next edge
            std::vector<uint32_t> firstEdge(count, kNone);
            std::vector<uint32_t> order; // reversed-graph post order
            number_.assign(count, kNone);
            std::vector<bool> ends(count, false);
            for (uint32_t n = 1; n < count; ++n)
            {
                llvm::BasicBlock* bb = blocks[n - 1];
                ends[n] = llvm::succ_begin(bb) == llvm::succ_end(bb) || BlockTerminatesProgram(bb, proven);
                if (ends[n]) continue;
                for (llvm::BasicBlock* s : llvm::successors(bb))
                    if (uint32_t to = NodeOf(s); to != kNone)
                    {
                        edges.push_back({ n, firstEdge[to] });
                        firstEdge[to] = (uint32_t)edges.size() - 1;
                    }
            }
            std::vector<bool> seen(count, false);
            std::vector<std::pair<uint32_t, uint32_t>> stack; // node, next edge to follow
            auto visitFrom = [&](uint32_t start) {
                seen[start] = true;
                stack.push_back({ start, firstEdge[start] });
                while (!stack.empty())
                {
                    auto& [node, edge] = stack.back();
                    if (edge == kNone)
                    {
                        number_[node] = (uint32_t)order.size();
                        order.push_back(node);
                        stack.pop_back();
                        continue;
                    }
                    const uint32_t pred = edges[edge].first;
                    edge = edges[edge].second;
                    if (seen[pred]) continue;
                    seen[pred] = true;
                    stack.push_back({ pred, firstEdge[pred] });
                }
            };
            for (uint32_t n = 1; n < count; ++n)
                if (ends[n] && !seen[n]) visitFrom(n);
            // What no end reaches backwards never leaves the function: it is an end of its own.
            for (uint32_t n = 1; n < count; ++n)
                if (!seen[n])
                {
                    ends[n] = true;
                    number_[n] = (uint32_t)order.size();
                    order.push_back(n);
                }
            number_[kRoot] = (uint32_t)order.size();
            parent_[kRoot] = kRoot;
            for (uint32_t n = 1; n < count; ++n)
                if (ends[n]) parent_[n] = kRoot;

            for (bool changed = true; changed;)
            {
                changed = false;
                for (auto it = order.rbegin(); it != order.rend(); ++it)
                {
                    const uint32_t n = *it;
                    if (ends[n]) continue;
                    uint32_t meet = kNone;
                    for (llvm::BasicBlock* s : llvm::successors(blocks[n - 1]))
                    {
                        const uint32_t other = NodeOf(s);
                        if (other == kNone || parent_[other] == kNone) continue;
                        meet = meet == kNone ? other : NearestCommon(meet, other);
                    }
                    if (meet != kNone && parent_[n] != meet) { parent_[n] = meet; changed = true; }
                }
            }
        }

        // kNone for a block that is not reachable from the entry.
        uint32_t NodeOf(llvm::BasicBlock* bb) const
        {
            auto it = node_.find(bb);
            return it == node_.end() ? kNone : it->second;
        }
        uint32_t NearestCommon(uint32_t a, uint32_t b) const
        {
            while (a != b)
            {
                while (number_[a] < number_[b]) a = parent_[a];
                while (number_[b] < number_[a]) b = parent_[b];
            }
            return a;
        }
        uint32_t Parent(uint32_t node) const { return parent_[node]; }
        llvm::BasicBlock* Block(uint32_t node) const { return blocks_[node - 1]; }

        static constexpr uint32_t kNone = UINT32_MAX;

    private:
        const std::vector<llvm::BasicBlock*>& blocks_;
        llvm::DenseMap<llvm::BasicBlock*, uint32_t> node_;
        std::vector<uint32_t> parent_;
        std::vector<uint32_t> number_; // reversed-graph post order: a parent's is the larger
    };

    inline void SortUnique(CdSet& s)
    {
        std::sort(s.begin(), s.end());
        s.erase(std::unique(s.begin(), s.end()), s.end());
    }

    // Control dependence of every reachable block, with the transitive closure computed LAZILY.
    //
    // Direct(X) holds edge (B -> S) when X post-dominates S but not B. Closure(X) folds in
    // Closure(B) for each such B, so a block nested two levels deep carries both enclosing
    // decisions (this is what makes the loop-carried case work - the loop body is
    // control-dependent on the loop condition).
    //
    // Only event blocks are ever compared, but a long chain of `if (c) return;` guards makes
    // block i transitively dependent on all i preceding guard edges; materializing and
    // fixpointing that for every block was O(B^3) (2000 guards = minutes). Closure(X) instead
    // walks the "block -> branch block of each direct edge" graph once with a visited set,
    // concatenates the direct sets it meets, and memoizes the finished result; a cycle (a loop
    // header depends on its own back-edge branch) is absorbed by the visited set, and a memoized
    // block on the walk is taken whole because its closure is already complete.
    class ControlDependence
    {
    public:
        ControlDependence() = default;

        ControlDependence(const std::vector<llvm::BasicBlock*>& blocks, const NoReturnSet* proven)
        {
            const PostDominatorTree tree(blocks, proven);
            for (llvm::BasicBlock* bb : blocks)
            {
                // An invoke's unwind edge never reaches code after the call, so it is no decision
                // a later event can be guarded by: only the normal edge is a branch here.
                std::vector<llvm::BasicBlock*> succs;
                if (auto* inv = llvm::dyn_cast_or_null<llvm::InvokeInst>(bb->getTerminatorOrNull()))
                    succs.push_back(inv->getNormalDest());
                else
                    succs.assign(llvm::succ_begin(bb), llvm::succ_end(bb));
                if (succs.size() < 2) continue;
                const uint32_t branch = tree.NodeOf(bb);
                for (llvm::BasicBlock* s : succs)
                {
                    // Every X with X pdom S and not X pdom B: the path from S up to where B's joins.
                    // A successor listed twice repeats its edges, which SortUnique drops.
                    const uint32_t from = tree.NodeOf(s);
                    if (from == PostDominatorTree::kNone) continue;
                    const uint32_t joins = tree.NearestCommon(from, branch);
                    for (uint32_t n = from; n != joins; n = tree.Parent(n))
                        direct_[tree.Block(n)].push_back({ bb, s });
                    // bb post-dominates s: s leads back to bb, so bb reruns only along this edge.
                    if (joins == branch) self_[bb].push_back({ bb, s });
                }
            }
            for (auto& [x, set] : direct_) SortUnique(set);
            for (auto& [x, set] : self_) SortUnique(set);
        }

        const CdSet& Direct(llvm::BasicBlock* x) const
        {
            auto it = direct_.find(x);
            return it == direct_.end() ? empty_ : it->second;
        }

        const CdSet& Closure(llvm::BasicBlock* x)
        {
            if (auto it = closure_.find(x); it != closure_.end()) return it->second;
            CdSet out;
            std::unordered_set<llvm::BasicBlock*> visited{ x };
            std::vector<llvm::BasicBlock*> work{ x };
            while (!work.empty())
            {
                llvm::BasicBlock* cur = work.back();
                work.pop_back();
                if (cur != x)
                    if (auto it = closure_.find(cur); it != closure_.end())
                    {
                        out.insert(out.end(), it->second.begin(), it->second.end());
                        continue;
                    }
                const CdSet& d = Direct(cur);
                out.insert(out.end(), d.begin(), d.end());
                for (const CdEdge& e : d)
                    if (visited.insert(e.first).second) work.push_back(e.first);
            }
            SortUnique(out);
            return closure_[x] = std::move(out);
        }

        /*
         * A move's control dependence: Closure(x) plus x's own back edges. Direct() excludes the
         * branch block itself, so a move in a loop's condition / latch block (a do-while condition
         * consume) would otherwise look guarded from the next iteration's body.
         */
        const CdSet& WitnessClosure(llvm::BasicBlock* x)
        {
            auto sit = self_.find(x);
            if (sit == self_.end()) return Closure(x);
            if (auto it = witness_.find(x); it != witness_.end()) return it->second;
            CdSet out = Closure(x);
            out.insert(out.end(), sit->second.begin(), sit->second.end());
            SortUnique(out);
            return witness_[x] = std::move(out);
        }

    private:
        std::unordered_map<llvm::BasicBlock*, CdSet> direct_;
        std::unordered_map<llvm::BasicBlock*, CdSet> self_;
        std::unordered_map<llvm::BasicBlock*, CdSet> closure_;
        std::unordered_map<llvm::BasicBlock*, CdSet> witness_;
        static inline const CdSet empty_{};
    };

    // Both sides sorted and unique (SortUnique), so containment is one linear merge.
    inline bool IsSubset(const CdSet& small, const CdSet& big)
    {
        if (small.size() > big.size()) return false;
        auto b = big.begin();
        for (const CdEdge& e : small)
        {
            while (b != big.end() && *b < e) ++b;
            if (b == big.end() || *b != e) return false;
        }
        return true;
    }

    inline void ApplyEvent(NullState& s, const Event& e)
    {
        switch (e.kind)
        {
        case EventKind::SetNull:
            if (e.joinConsumed) s[e.name].joinConsumedMoves.insert(e.block);
            else (e.pointeeMove ? s[e.name].pointeeMoves : s[e.name].wholeMoves).insert(e.block);
            break;
        case EventKind::ClearNull:
        case EventKind::ClearFields:
            // Re-binding a struct path also re-initializes every field path under it ("s" -> "s.p").
            for (auto it = s.lower_bound(e.name); it != s.end() && it->first.starts_with(e.name); )
                it = (it->first.size() > e.name.size() ? it->first[e.name.size()] == '.'
                                                       : e.kind == EventKind::ClearNull)
                    ? s.erase(it) : std::next(it);
            break;
        case EventKind::Read:      s.erase(e.name);           break;
        case EventKind::EscapeFields:
        case EventKind::Escape:
        case EventKind::Clobber:
        case EventKind::Deref:                                break;
        }
    }

    inline void MergeInto(NullState& into, const NullState& from)
    {
        for (const auto& [name, w] : from)
        {
            into[name].wholeMoves.insert(w.wholeMoves.begin(), w.wholeMoves.end());
            into[name].pointeeMoves.insert(w.pointeeMoves.begin(), w.pointeeMoves.end());
            into[name].joinConsumedMoves.insert(w.joinConsumedMoves.begin(), w.joinConsumedMoves.end());
        }
    }

    /*
     * Indirect paths (Event::indirect): a consumed `ps->p` / `this->p` / `a[0].p` / static or
     * global field may be re-initialized through another name, so its moved mark is cleared by
     * any later instruction that could write it - every call except intrinsics and read-only
     * callees, and every store of a non-null pointer or aggregate. A store into a local alloca
     * whose address was not captured before it can only re-initialize a path rooted in THAT slot.
     * Clobbers are interleaved with the block's events by event anchor position.
     */
    inline void InterleaveIndirectClobbers(
        llvm::Function* F,
        std::unordered_map<llvm::BasicBlock*, std::vector<const Event*>>& byBlock,
        const std::unordered_set<std::string>& escaped,
        std::deque<Event>& clobbers)
    {
        std::unique_ptr<llvm::DominatorTree> dt;
        std::unordered_map<const llvm::AllocaInst*, bool> everCaptured;
        auto storeTarget = [&](const llvm::Instruction& inst, const llvm::Value* dest) -> const llvm::Value* {
            const llvm::Value* obj = llvm::getUnderlyingObject(dest);
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(obj);
            if (slot == nullptr) return nullptr;
            auto [memo, fresh] = everCaptured.try_emplace(slot, false);
            if (fresh) memo->second = llvm::PointerMayBeCaptured(slot, false);
            if (!memo->second) return slot;
            if (!dt) dt = std::make_unique<llvm::DominatorTree>(*F);
            return llvm::PointerMayBeCapturedBefore(slot, false, &inst, dt.get()) ? nullptr : slot;
        };
        // Returns false when `inst` cannot re-initialize an indirect path; else sets `target`
        // (null = may write anywhere).
        auto isClobber = [&](const llvm::Instruction& inst, const llvm::Value*& target) -> bool {
            const llvm::Value* dest = nullptr;
            target = nullptr;
            if (!movedf::MayReinitialize(inst, dest)) return false;
            if (dest != nullptr) target = storeTarget(inst, dest);
            return true;
        };
        for (llvm::BasicBlock& BB : *F)
        {
            auto listIt = byBlock.find(&BB);
            std::vector<const Event*> events;
            if (listIt != byBlock.end()) events = std::move(listIt->second);
            std::unordered_map<const llvm::Instruction*, int> index;
            int n = 0;
            for (const llvm::Instruction& inst : BB) index[&inst] = n++;
            auto positionOf = [&](const llvm::Instruction* anchor) {
                if (anchor == nullptr) return -1;
                auto it = index.find(anchor);
                return it == index.end() ? INT_MIN : it->second;
            };
            // Position = index of the anchor; an event runs before every instruction after it.
            std::vector<std::pair<int, const Event*>> placed;
            int running = -1;
            for (const Event* e : events)
            {
                int pos = positionOf(e->anchor);
                const bool indirectSet = e->kind == EventKind::SetNull && e->indirect;
                if (indirectSet && (pos == INT_MIN
                                    || std::ranges::any_of(e->destinationRoots, [&](const std::string& r) {
                                           return escaped.count(r) > 0; })))
                    continue;
                if (pos == INT_MIN) pos = running;
                running = std::max(running, pos);
                placed.push_back({ running, e });
            }
            std::vector<const Event*> merged;
            size_t next = 0;
            n = 0;
            for (const llvm::Instruction& inst : BB)
            {
                while (next < placed.size() && placed[next].first < n) merged.push_back(placed[next++].second);
                const llvm::Value* target = nullptr;
                if (isClobber(inst, target))
                {
                    Event c;
                    c.block = &BB;
                    c.kind = EventKind::Clobber;
                    c.rootStorage = target;
                    clobbers.push_back(c);
                    merged.push_back(&clobbers.back());
                }
                n++;
            }
            while (next < placed.size()) merged.push_back(placed[next++].second);
            if (!merged.empty()) byBlock[&BB] = std::move(merged);
            else if (listIt != byBlock.end()) byBlock.erase(listIt);
        }
    }

    // Forward union fixpoint carrying, per name, the set of move blocks still un-read and
    // un-revived on some path to here; then a replay that reports a dereference whose
    // control-dependence set is contained in some surviving witness's.
    inline std::vector<Divergence> AnalyzeFunction(llvm::Function* F, const std::vector<Event>& events,
                                                   const NoReturnSet* proven)
    {
        std::vector<Divergence> out;
        if (!F || F->isDeclaration() || F->empty()) return out;

        std::unordered_set<std::string> escaped;
        bool haveSet = false;
        for (const auto& e : events)
        {
            if (!e.block || e.block->getParent() != F) continue;
            if (e.kind == EventKind::Escape || e.kind == EventKind::EscapeFields) escaped.insert(e.name);
            else if (e.kind == EventKind::SetNull) haveSet = true;
        }
        if (!haveSet) return out; // fast path: nothing in F was ever explicitly moved out

        std::unordered_map<llvm::BasicBlock*, std::vector<const Event*>> byBlock;
        for (const auto& e : events)
        {
            if (!e.block || e.block->getParent() != F) continue;
            // A field path ("s.p") is unchecked once its root escaped: an alias may rewrite it.
            if (e.kind == EventKind::Escape || e.kind == EventKind::EscapeFields
                || escaped.count(e.name) || escaped.count(e.name.substr(0, e.name.find('.'))))
                continue;
            byBlock[e.block].push_back(&e);
        }
        if (byBlock.empty()) return out;

        std::unordered_map<std::string, const llvm::Value*> indirectRoots;
        for (const auto& [bb, list] : byBlock)
            for (const Event* e : list)
                if (e->kind == EventKind::SetNull && e->indirect) indirectRoots[e->name] = e->rootStorage;
        std::deque<Event> clobbers;
        if (!indirectRoots.empty()) InterleaveIndirectClobbers(F, byBlock, escaped, clobbers);
        auto apply = [&](NullState& s, const Event& e) {
            if (e.kind != EventKind::Clobber) { ApplyEvent(s, e); return; }
            for (const auto& [name, root] : indirectRoots)
                if (e.rootStorage == nullptr || e.rootStorage == root) s.erase(name);
        };

        // Entry-reachable blocks only - an aborted scoped expect_error can leave stale,
        // unreachable blocks whose state must not leak into a live dereference.
        std::unordered_map<llvm::BasicBlock*, int> rpo = movedf::ComputeRpoIndex(F);
        std::vector<llvm::BasicBlock*> blocks;
        for (auto& BB : *F) if (rpo.count(&BB)) blocks.push_back(&BB);
        std::sort(blocks.begin(), blocks.end(),
                  [&](llvm::BasicBlock* a, llvm::BasicBlock* b) { return rpo[a] < rpo[b]; });

        ControlDependence cd(blocks, proven);

        std::unordered_map<llvm::BasicBlock*, NullState> blockOut;
        for (llvm::BasicBlock* bb : blocks) blockOut[bb];
        llvm::BasicBlock* entry = &F->getEntryBlock();

        bool changed = true;
        while (changed)
        {
            changed = false;
            for (llvm::BasicBlock* bb : blocks)
            {
                NullState in;
                if (bb != entry)
                    for (llvm::BasicBlock* pred : llvm::predecessors(bb))
                        if (rpo.count(pred)) MergeInto(in, blockOut[pred]);
                NullState result = std::move(in);
                if (auto it = byBlock.find(bb); it != byBlock.end())
                    for (const Event* e : it->second) apply(result, *e);
                if (result != blockOut[bb]) { blockOut[bb] = std::move(result); changed = true; }
            }
        }

        std::unordered_set<std::string> seen;
        std::unordered_map<std::string, std::unordered_set<llvm::BasicBlock*>> fieldReadBranches;
        // Every value a branch condition depends on, through loads and compiler temp slots.
        std::unordered_map<const llvm::Value*, std::unordered_set<llvm::BasicBlock*>> branchesByValue;
        // Stores that reach THIS load: scan backwards from the load, nearest store per path.
        auto reachingStores = [](const llvm::LoadInst* load, std::vector<const llvm::Value*>& out)
        {
            const llvm::Value* slot = load->getPointerOperand();
            std::unordered_set<llvm::BasicBlock*> seenBlocks;
            std::vector<std::pair<llvm::BasicBlock*, const llvm::Instruction*>> pending;
            pending.push_back({ const_cast<llvm::BasicBlock*>(load->getParent()),
                                llvm::cast<llvm::Instruction>(load) });
            while (!pending.empty())
            {
                auto [bb, from] = pending.back();
                pending.pop_back();
                if (from == nullptr && !seenBlocks.insert(bb).second) continue;
                bool passed = from == nullptr;
                bool stored = false;
                for (auto it = bb->rbegin(); it != bb->rend() && !stored; ++it)
                {
                    if (!passed) { passed = &*it == from; continue; }
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it);
                        store != nullptr && store->getPointerOperand() == slot)
                    {
                        out.push_back(store->getValueOperand());
                        stored = true;
                    }
                }
                if (!stored)
                    for (llvm::BasicBlock* pred : llvm::predecessors(bb))
                        pending.push_back({ pred, nullptr });
            }
        };
        for (llvm::BasicBlock* branchBlock : blocks)
        {
            auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(branchBlock->getTerminatorOrNull());
            if (branch == nullptr || !branch->isConditional()) continue;
            std::unordered_set<const llvm::Value*> visited;
            std::vector<const llvm::Value*> work{ branch->getCondition() };
            while (!work.empty())
            {
                const llvm::Value* value = work.back();
                work.pop_back();
                if (!visited.insert(value).second) continue;
                branchesByValue[value].insert(branchBlock);
                // Only the && / || result slots ("cond.*") are followed; user locals never
                // carry a field exemption, so a saved bool cannot tie an earlier read to a branch.
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                    if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                        slot != nullptr && slot->getName().starts_with("cond."))
                        reachingStores(load, work);
                if (auto* inst = llvm::dyn_cast<llvm::Instruction>(value))
                    for (const llvm::Use& operand : inst->operands())
                        work.push_back(operand.get());
            }
        }
        for (const auto& e : events)
            if (e.kind == EventKind::Read && e.block && e.block->getParent() == F)
                for (const llvm::Value* read : { e.readStorage, e.readValue })
                    if (read != nullptr)
                        if (auto it = branchesByValue.find(read); it != branchesByValue.end())
                            fieldReadBranches[e.name].insert(it->second.begin(), it->second.end());
        for (llvm::BasicBlock* bb : blocks)
        {
            auto it = byBlock.find(bb);
            if (it == byBlock.end()) continue;
            NullState running;
            if (bb != entry)
                for (llvm::BasicBlock* pred : llvm::predecessors(bb))
                    if (rpo.count(pred)) MergeInto(running, blockOut[pred]);
            for (const Event* e : it->second)
            {
                if (e->kind != EventKind::Deref) { apply(running, *e); continue; }
                if (e->line <= 0) continue;
                auto wit = running.find(e->name);
                if (wit == running.end()) continue;
                bool foundUnguardedWitness = false;
                bool allUnguardedWitnessesArePointeeMoves = true;
                // A later condition cannot prove a unique field is non-null; only a field read
                // in the condition clears this path's moved witness.
                const CdSet& derefCd = cd.Closure(bb);
                auto inspectWitnesses = [&](const auto& witnesses, bool isPointeeMove) {
                    for (llvm::BasicBlock* m : witnesses)
                        if (IsSubset(derefCd, cd.WitnessClosure(m)))
                        {
                            foundUnguardedWitness = true;
                            allUnguardedWitnessesArePointeeMoves &= isPointeeMove;
                        }
                };
                auto inspectJoinWitnesses = [&](const auto& witnesses) {
                    for (llvm::BasicBlock* m : witnesses)
                    {
                        const CdSet& moveCd = cd.Closure(m);
                        bool hasFieldReadGuard = false;
                        auto readIt = fieldReadBranches.find(e->name);
                        for (const CdEdge& edge : derefCd)
                            if (!std::binary_search(moveCd.begin(), moveCd.end(), edge)
                                && readIt != fieldReadBranches.end()
                                && readIt->second.count(edge.first))
                            {
                                hasFieldReadGuard = true;
                                break;
                            }
                        if (!hasFieldReadGuard)
                        {
                            foundUnguardedWitness = true;
                            allUnguardedWitnessesArePointeeMoves = false;
                        }
                    }
                };
                inspectWitnesses(wit->second.wholeMoves, false);
                inspectWitnesses(wit->second.pointeeMoves, true);
                inspectJoinWitnesses(wit->second.joinConsumedMoves);
                if (!foundUnguardedWitness) continue;
                if (seen.insert(e->name + ":" + std::to_string(e->line) + ":" +
                                std::to_string(e->col)).second)
                    out.push_back({ e->name, e->line, e->col,
                                    allUnguardedWitnessesArePointeeMoves });
            }
        }
        return out;
    }
}
