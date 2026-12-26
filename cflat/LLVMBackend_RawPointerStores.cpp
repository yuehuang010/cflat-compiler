#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#pragma warning(pop)
#include <antlr4-runtime.h>
#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "TypeMangling.h"
#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

/*
 * An owning local handed to a helper that keeps the raw pointer: `void fr(LN* x) { h = x; }` called
 * as `LN* x = new LN(k); fr(x);`. The local still owns the object and frees it at scope exit, so the
 * kept pointer dangles. Every question is answered from finished IR at the end of the module, so a
 * warm core cache and a cold one read the same bodies and nothing is added to the cache.
 *
 * Polarity: a program that runs rightly must never be refused. A call is refused only when nothing
 * that can run after the store could take the pointer out again or end the object that holds it:
 * a write that MAY hit the spot is enough, on any path and in any callee, and so is a call that
 * cannot be read. Anything unmodelled proves nothing and the call is accepted.
 */
class LLVMBackend::RawPointerStoreAnalysis
{
public:
    explicit RawPointerStoreAnalysis(LLVMBackend& backend) : backend_(backend) {}

    // True when some path stores the argument in longer-lived memory and then frees the local.
    bool Refuses(RawPointerStoreSite& site);

private:
    using Value = llvm::Value;
    using Instruction = llvm::Instruction;
    using Function = llvm::Function;

    // Where a pointer was stored, spelled so that another access can be compared with it.
    struct Place
    {
        const llvm::StructType* Owner = nullptr;   // innermost struct whose field holds it
        unsigned Field = 0;
        const Value* Variable = nullptr;           // the global or pointer local itself, no field
        bool Element = false;                      // an element of the array the field points at
        bool Bare = false;                         // `*param`: only the caller can name it
        bool Named() const { return Owner != nullptr || Variable != nullptr; }
        bool SameSpot(const Place& other) const
        {
            if (Owner != nullptr || other.Owner != nullptr)
                return Owner == other.Owner && Field == other.Field;
            return Variable != nullptr && Variable == other.Variable;
        }
        auto Key() const { return std::make_tuple(Owner, Field, Variable, Element, Bare); }
        bool operator<(const Place& other) const { return Key() < other.Key(); }
    };
    // The places whose change may mean that the kept pointer is gone.
    struct Watch
    {
        std::vector<Place> Holding;                // the spot (first) and the objects around it
        std::vector<Place> Beside;                 // counters and flags kept outside the holding object
        std::vector<Place> Through;                // pointers the holding object was reached by
        bool AnyFree = false;                      // freeing something is enough
        bool Clears = false;                       // counting up and setting to true do not count

        static void Join(std::vector<Place>& into, const std::vector<Place>& from)
        {
            for (const Place& p : from)
                if (std::ranges::none_of(into, [&](const Place& q) { return q.Key() == p.Key(); })) into.push_back(p);
        }
        void Join(const Watch& other)
        {
            Join(Holding, other.Holding);
            Join(Beside, other.Beside);
            Join(Through, other.Through);
        }
    };
    // `Fill` grows a counter or sets a flag: in the helper that stores, that belongs to the store.
    enum class WriteKind { Fill, Scalar, Null, Pointer, Whole };
    struct Write { Place At; WriteKind Kind = WriteKind::Scalar; const llvm::Type* Stored = nullptr;
                   bool Grows = false; };        // `n++`, `ready = true`
    // What one function body does, its callees left out.
    struct Effects
    {
        std::vector<Write> Writes;
        std::vector<Place> Stamps;                 // numbers the written numbers were read from
        std::vector<Place> Frees;
        std::vector<const Function*> Callees;
        bool FreesAny = false;
        bool Unknown = false;                      // an indirect call
    };
    enum class Root { Global, Argument, Local, OuterPointer, Fresh, Self };
    struct Origin { Root Kind; const Value* Object = nullptr; bool Deep = false; };
    using Origins = llvm::SmallVector<Origin, 4>;

    struct Kept { const Value* Global = nullptr; unsigned Argument = 0; Watch Where; };
    struct Summary
    {
        std::vector<Kept> Stores;
        bool ReturnsPointer = false;               // the parameter itself comes back
        bool ReturnsHolder = false;                // an object holding the parameter comes back
    };
    // One function under analysis: a helper (SelfArgument) or the function that owns the local.
    struct Frame
    {
        const Function* Fn = nullptr;
        int SelfArgument = -1;
        const RawPointerStoreSite* Site = nullptr;
        bool Outer(const Value* v) const { return Site != nullptr && Site->OuterStorage.contains(v); }
        bool IsSelfSlot(const Value* v) const { return Site != nullptr && v == Site->Slot; }
    };
    // A value that is the pointer, or an object / aggregate that holds it since `Since`.
    struct Tracked
    {
        const Value* V = nullptr;
        const Instruction* Since = nullptr;
        Watch Inner;
    };
    struct Event { const Instruction* At; Origin To; Watch Where; std::vector<Place> Guards = {}; };
    // What a borrow handed back points into, and the pointers it was read through.
    struct Returned { Origins From; std::vector<Place> Through; };

    static constexpr int kMaxDepth = 32;
    static constexpr int kMaxSummaries = 4000;
    static constexpr size_t kMaxReach = 4000;

    LLVMBackend& backend_;
    std::map<std::pair<const Function*, unsigned>, Summary> summaries_;
    std::set<std::pair<const Function*, unsigned>> summaryInProgress_;
    std::map<const Function*, Returned> returnOrigins_;
    std::map<const Function*, Effects> effects_;
    std::map<std::vector<Place>, int> watchIds_;
    std::map<std::pair<const Function*, int>, bool> reaches_;
    std::optional<llvm::TargetLibraryInfoImpl> library_;
    std::set<const Function*> returnInProgress_;
    std::map<const Function*, bool> neverReturns_;
    std::map<const Function*, bool> readsUnique_;
    std::map<Place, std::vector<Place>> guards_;
    int summaryBudget_ = 0;

    bool Readable(const Function* fn) const
    {
        if (fn == nullptr || fn->isDeclaration() || fn->isIntrinsic()) return false;
        // A warm core cache reads bodies on demand.
        if (fn->isMaterializable())
            if (auto error = const_cast<Function*>(fn)->materialize())
            {
                llvm::consumeError(std::move(error));
                return false;
            }
        return !fn->empty() && backend_.FunctionBodyIsReadable(fn);
    }

    static bool IsPointerSlot(const llvm::AllocaInst* slot)
    {
        return slot != nullptr && !slot->isArrayAllocation() && slot->getAllocatedType()->isPointerTy();
    }

    static bool IsReleaseCall(const llvm::CallBase* call)
    {
        const Function* callee = call->getCalledFunction();
        return callee != nullptr && callee->getName().contains("operator delete");
    }

    // The destructor call that releases a unique local's struct slot at its scope exit.
    static bool IsUniqueDestructorOf(const Frame& frame, const llvm::CallBase* call)
    {
        if (call == nullptr || call->arg_size() == 0) return false;
        const Function* callee = call->getCalledFunction();
        return callee != nullptr && IsDestructor(callee) && call->getMetadata(kScopeReleaseMetadata) != nullptr
            && frame.IsSelfSlot(llvm::getUnderlyingObject(call->getArgOperand(0)));
    }

    static bool HoldsUnique(const Frame& frame) { return frame.Site != nullptr && frame.Site->UniqueSlot; }

    // `get`, `operator->`, `valid`: a core unique<T> method that only reads its object.
    bool ReadsUnique(const Value* v)
    {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(v);
        const Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        if (callee == nullptr) return false;
        const auto [known, fresh] = readsUnique_.try_emplace(callee, false);
        if (!fresh || backend_.CoreUniqueMethod(call) == nullptr || !Readable(callee)) return known->second;
        const Effects& does = EffectsOf(callee);
        return known->second = does.Writes.empty() && does.Callees.empty() && !does.FreesAny && !does.Unknown;
    }

    // The unique<T> variable a method result was read from: the result is the pointer it holds.
    const Value* UniqueReadFrom(const Value* v)
    {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(v);
        return call != nullptr && call->arg_size() > 0 && call->getType()->isPointerTy() && ReadsUnique(call)
            ? llvm::getUnderlyingObject(call->getArgOperand(0)) : nullptr;
    }

    // ~unique<T> of the local frees the object: may the object's own destructor take the pointer out?
    bool PointeeDestructorTakesOut(const Instruction* release, const Watch& watch)
    {
        const Function* wrapper = llvm::cast<llvm::CallBase>(release)->getCalledFunction();
        if (!Readable(wrapper)) return true;
        const Effects& does = EffectsOf(wrapper);
        return does.Unknown || std::ranges::any_of(does.Callees, [&](const Function* next) {
            return !next->getName().contains("__delete_aligned") && CalleeTakesOut(next, watch); });
    }

    static bool IsAllocation(const Function* callee) { return callee->getName().contains("operator new"); }

    static bool IsDestructor(const Function* callee)
    {
        return callee->getName().starts_with("_~") || callee->getName().contains(".dtor");
    }

    // The one value a pointer slot ever holds, null stores aside.
    static const Value* OnlyStoredValue(const llvm::AllocaInst* slot)
    {
        const Value* only = nullptr;
        for (const llvm::User* user : slot->users())
        {
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getPointerOperand() != slot
                || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) continue;
            if (only != nullptr && only != store->getValueOperand()) return nullptr;
            only = store->getValueOperand();
        }
        return only;
    }

    // `around` collects every struct field on the way, innermost first.
    Place PlaceOf(const Value* address, int depth = 0, std::vector<Place>* around = nullptr) const
    {
        Place place;
        bool stepped = false;
        while (true)
        {
            // stripPointerCasts would also drop the all-zero GEP that names a first field.
            while (llvm::Operator::getOpcode(address) == Instruction::AddrSpaceCast)
                address = llvm::cast<llvm::Operator>(address)->getOperand(0);
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address))
            {
                llvm::SmallVector<std::pair<const llvm::StructType*, const Value*>, 4> steps;
                for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
                    steps.push_back({ it.getStructTypeOrNull(), it.getOperand() });
                for (const auto& [type, index] : llvm::reverse(steps))
                {
                    if (type != nullptr)
                    {
                        const auto field = (unsigned)llvm::cast<llvm::ConstantInt>(index)->getZExtValue();
                        if (around != nullptr) around->push_back({ type, field });
                        if (place.Owner != nullptr) continue;
                        place.Owner = type;
                        place.Field = field;
                        if (around == nullptr) return place;
                        continue;
                    }
                    const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(index);
                    if (place.Owner == nullptr && (constant == nullptr || !constant->isZero()))
                        place.Element = true;
                }
                stepped = true;
                address = gep->getPointerOperand();
                continue;
            }
            if (place.Owner != nullptr) return place;
            if (llvm::isa<llvm::GlobalVariable>(address)) { place.Variable = address; return place; }
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address))
            {
                place.Variable = slot;
                return place;
            }
            if (llvm::isa<llvm::Argument>(address)) { place.Bare = !stepped; return place; }
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(address);
            if (load == nullptr || depth > kMaxDepth) return place;
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot == nullptr)
            {
                // `data[i]`, `*field`: the field the array pointer was read from names the spot.
                Place holder = PlaceOf(load->getPointerOperand(), depth + 1, around);
                holder.Element = true;
                holder.Bare = false;
                return holder;
            }
            const Value* held = OnlyStoredValue(slot);
            if (held == nullptr || depth++ > kMaxDepth) return place;
            address = held;
        }
    }

    void Add(Origins& out, Root kind, const Value* object, bool deep = false) const
    {
        for (Origin& o : out)
            if (o.Kind == kind && o.Object == object) { o.Deep |= deep; return; }
        out.push_back({ kind, object, deep });
    }

    // The by-value parameter a stack copy was made from.
    static const llvm::Argument* CopiedParameter(const Value* slot)
    {
        for (const llvm::User* user : slot->users())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                if (store->getPointerOperand() == slot)
                    if (const auto* arg = llvm::dyn_cast<llvm::Argument>(store->getValueOperand())) return arg;
        return nullptr;
    }

    // `deep`: the pointer was read out of the object being named, not the address of that object.
    void Trace(const Frame& frame, const Value* pointer, Origins& out,
               llvm::SmallPtrSetImpl<const Value*>& seen, std::vector<Place>* through = nullptr, bool deep = false)
    {
        const Value* object = llvm::getUnderlyingObject(pointer, 0);
        if (llvm::isa<llvm::ConstantPointerNull>(object)) return;
        if (llvm::isa<llvm::GlobalVariable>(object)) { Add(out, Root::Global, object); return; }
        if (const auto* arg = llvm::dyn_cast<llvm::Argument>(object))
        {
            Add(out, (int)arg->getArgNo() == frame.SelfArgument ? Root::Self : Root::Argument, arg, deep);
            return;
        }
        if (llvm::isa<llvm::AllocaInst>(object))
        {
            // What a by-value parameter points at belongs to the caller.
            const llvm::Argument* copied = deep ? CopiedParameter(object) : nullptr;
            Add(out, copied != nullptr ? Root::Argument : Root::Local, copied != nullptr ? copied : object);
            return;
        }
        if (!seen.insert(object).second) return;
        if (HoldsUnique(frame) && frame.IsSelfSlot(UniqueReadFrom(object)))
        {
            Add(out, Root::Self, frame.Site->Slot);
            return;
        }
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(object))
        {
            const Value* from = load->getPointerOperand();
            // The first field of a unique local's struct slot is the pointer itself.
            if (const auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(from);
                field != nullptr && HoldsUnique(frame)
                && field->hasAllZeroIndices() && load->getType()->isPointerTy()
                && frame.IsSelfSlot(llvm::getUnderlyingObject(field)))
            { Add(out, Root::Self, llvm::getUnderlyingObject(field)); return; }
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(from);
            if (!IsPointerSlot(slot))
            {
                if (through != nullptr) Watch::Join(*through, { PlaceOf(from) });
                Trace(frame, from, out, seen, through, true);
                return;
            }
            if (frame.IsSelfSlot(slot)) { Add(out, Root::Self, slot); return; }
            if (frame.Outer(slot)) { Add(out, Root::OuterPointer, slot); return; }
            if (!seen.insert(slot).second) return;
            for (const llvm::User* user : slot->users())
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    if (store->getPointerOperand() == slot)
                        Trace(frame, store->getValueOperand(), out, seen, through, deep);
            return;
        }
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(object))
        {
            Trace(frame, select->getTrueValue(), out, seen, through, deep);
            Trace(frame, select->getFalseValue(), out, seen, through, deep);
            return;
        }
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(object))
        {
            for (const Value* incoming : phi->incoming_values()) Trace(frame, incoming, out, seen, through, deep);
            return;
        }
        const auto* call = llvm::dyn_cast<llvm::CallBase>(object);
        if (call == nullptr) return;
        // A borrow handed back points into what the callee was given; anything else is a new object.
        const Function* callee = call->getCalledFunction();
        const Returned* returned = ReturnOrigins(callee);
        if (returned == nullptr) { Add(out, Root::Fresh, call); return; }
        if (through != nullptr) Watch::Join(*through, returned->Through);
        for (const Origin& origin : returned->From)
        {
            if (origin.Kind == Root::Global) Add(out, Root::Global, origin.Object);
            else if (origin.Kind == Root::Fresh) Add(out, Root::Fresh, call);
            else if (origin.Kind == Root::Argument)
            {
                const unsigned index = llvm::cast<llvm::Argument>(origin.Object)->getArgNo();
                if (index < call->arg_size() && call->getArgOperand(index)->getType()->isPointerTy())
                    Trace(frame, call->getArgOperand(index), out, seen, through, deep || origin.Deep);
            }
        }
    }

    Origins OriginsOf(const Frame& frame, const Value* pointer, std::vector<Place>* through = nullptr)
    {
        Origins out;
        llvm::SmallPtrSet<const Value*, 16> seen;
        Trace(frame, pointer, out, seen, through);
        return out;
    }

    // The local itself, read again.
    bool IsThePointer(const Frame& frame, const Value* v)
    {
        if (!v->getType()->isPointerTy()) return false;
        const Origins from = OriginsOf(frame, v);
        return !from.empty() && std::ranges::all_of(from, [](const Origin& o) { return o.Kind == Root::Self && !o.Deep; });
    }

    // Null: the callee makes a new object, or cannot be read.
    const Returned* ReturnOrigins(const Function* fn)
    {
        if (fn == nullptr || !fn->getReturnType()->isPointerTy()
            || fn->getName().contains("operator new") || backend_.CalleeReturnsOwned(fn)) return nullptr;
        if (auto it = returnOrigins_.find(fn); it != returnOrigins_.end()) return &it->second;
        if (!Readable(fn) || returnInProgress_.size() > (size_t)kMaxDepth
            || !returnInProgress_.insert(fn).second) return nullptr;
        Frame frame;
        frame.Fn = fn;
        Returned all;
        llvm::SmallPtrSet<const Value*, 16> seen;
        for (const auto& block : *fn)
            if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator()))
                Trace(frame, ret->getReturnValue(), all.From, seen, &all.Through);
        returnInProgress_.erase(fn);
        return &returnOrigins_.emplace(fn, std::move(all)).first->second;
    }

    // `exit(1)`, or a function that always ends in one: no scope exit follows.
    bool NeverReturns(const Instruction* at, int depth = 0)
    {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(at);
        const Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        if (callee == nullptr || callee->isIntrinsic()) return false;
        if (callee->doesNotReturn()) return true;
        const llvm::StringRef name = callee->getName();
        if (name == "exit" || name == "_exit" || name == "_Exit" || name == "abort" || name == "quick_exit") return true;
        if (depth > 8 || !Readable(callee)) return false;
        if (const auto known = neverReturns_.find(callee); known != neverReturns_.end()) return known->second;
        neverReturns_[callee] = false;
        bool returns = false;
        ForEachAfter(&*callee->getEntryBlock().begin(), [&](const Instruction* next) {
            returns |= llvm::isa<llvm::ReturnInst>(next);
            return !returns && !NeverReturns(next, depth + 1); }, true);
        return neverReturns_[callee] = !returns;
    }

    // Visit every instruction that can run after `start`; the visitor returns false to end a path.
    static void ForEachAfter(const Instruction* start, const std::function<bool(const Instruction*)>& visit,
                             bool including = false)
    {
        llvm::SmallPtrSet<const llvm::BasicBlock*, 32> seen;
        llvm::SmallVector<const Instruction*, 16> work{ including ? start : start->getNextNode() };
        if (const auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(start))
            work.back() = &*invoke->getNormalDest()->begin();
        while (!work.empty())
        {
            const Instruction* at = work.pop_back_val();
            bool open = true;
            const Instruction* last = nullptr;
            for (; at != nullptr && open; at = at->getNextNode()) { last = at; open = visit(at); }
            if (!open || last == nullptr) continue;
            for (const llvm::BasicBlock* next : llvm::successors(last->getParent()))
                if (seen.insert(next).second) work.push_back(&*next->begin());
        }
    }

    static bool Reaches(const Instruction* from, const Instruction* to)
    {
        bool found = false;
        ForEachAfter(from, [&](const Instruction* at) { found |= at == to; return !found; });
        return found;
    }

    // What storing this value may mean for a pointer kept nearby.
    static WriteKind KindOf(const Value* v)
    {
        if (llvm::isa<llvm::ConstantPointerNull>(v)) return WriteKind::Null;
        if (v->getType()->isPointerTy()) return WriteKind::Pointer;
        if (v->getType()->isAggregateType()) return WriteKind::Whole;
        if (const auto* number = llvm::dyn_cast<llvm::ConstantInt>(v))
            return number->isZero() ? WriteKind::Scalar : WriteKind::Fill;
        // `set(x, n)` with `count = n`: the caller's number comes with the pointer. A flag may be false.
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(v); load != nullptr
            && v->getType()->isIntegerTy() && v->getType()->getIntegerBitWidth() > 8)
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()))
                if (const Value* only = OnlyStoredValue(slot); only != nullptr && llvm::isa<llvm::Argument>(only))
                    return WriteKind::Fill;
        if (const auto* sum = llvm::dyn_cast<llvm::BinaryOperator>(v); sum != nullptr && sum->getOpcode() == Instruction::Add)
            if (const auto* step = llvm::dyn_cast<llvm::ConstantInt>(sum->getOperand(1)))
                return step->getValue().isStrictlyPositive() ? WriteKind::Fill : WriteKind::Scalar;
        // `on = x != nullptr`
        if (const auto* test = llvm::dyn_cast<llvm::ICmpInst>(v))
            if (test->getPredicate() == llvm::ICmpInst::ICMP_NE && llvm::isa<llvm::ConstantPointerNull>(test->getOperand(1)))
                return WriteKind::Fill;
        return WriteKind::Scalar;
    }

    // A store or a block copy, as a write to a named place.
    // Counting up or setting a flag says that something is there, not that it is gone.
    static bool Grows(const Value* number)
    {
        if (const auto* flag = llvm::dyn_cast<llvm::ConstantInt>(number))
            return flag->getType()->isIntegerTy(1) && flag->isOne();
        const auto* sum = llvm::dyn_cast<llvm::BinaryOperator>(number);
        if (sum == nullptr || sum->getOpcode() != Instruction::Add) return false;
        return std::ranges::any_of(sum->operands(), [](const llvm::Use& part) {
            const auto* step = llvm::dyn_cast<llvm::ConstantInt>(part.get());
            return step != nullptr && step->getValue().isStrictlyPositive(); });
    }

    std::optional<Write> WriteOf(const Instruction* at) const
    {
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(at))
        {
            // The element count a function reports through its hidden last parameter.
            if (const auto* hidden = llvm::dyn_cast<llvm::Argument>(store->getPointerOperand());
                hidden != nullptr && !hidden->hasName() && store->getValueOperand()->getType()->isIntegerTy())
                return std::nullopt;
            return Write{ PlaceOf(store->getPointerOperand()), KindOf(store->getValueOperand()),
                          store->getValueOperand()->getType(), Grows(store->getValueOperand()) };
        }
        if (const auto* block = llvm::dyn_cast<llvm::MemIntrinsic>(at))
            return Write{ PlaceOf(block->getRawDest()), WriteKind::Whole, nullptr };
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(at); CoreMoveOf(call) != CoreByteMove::None)
        {
            // Stands for one store per element: chars, or whatever the list buffer is indexed by.
            const Value* to = call->getArgOperand(0);
            const llvm::Type* element = llvm::Type::getInt8Ty(at->getContext());
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(to);
                gep != nullptr && CoreMoveOf(call) == CoreByteMove::Slots) element = gep->getResultElementType();
            return Write{ PlaceOf(to), element->isPointerTy() ? WriteKind::Pointer
                : element->isAggregateType() ? WriteKind::Whole : WriteKind::Scalar, element };
        }
        return std::nullopt;
    }

    CoreByteMove CoreMoveOf(const llvm::CallBase* call) const
    {
        return call != nullptr ? backend_.CoreByteMoveOf(call->getCalledFunction()) : CoreByteMove::None;
    }

    // A C library function works on what it is given and calls nobody back.
    bool IsLibraryCall(const Function* callee)
    {
        if (!library_) library_.emplace(callee->getParent()->getTargetTriple());
        llvm::LibFunc known;
        if (!library_->getLibFunc(callee->getName(), known)) return callee->isVarArg() && !Readable(callee);
        return known != llvm::LibFunc_free && known != llvm::LibFunc_memset && known != llvm::LibFunc_memcpy
            && known != llvm::LibFunc_memmove && known != llvm::LibFunc_bzero && known != llvm::LibFunc_qsort;
    }

    const Effects& EffectsOf(const Function* fn)
    {
        const auto [it, fresh] = effects_.try_emplace(fn);
        Effects& all = it->second;
        if (!fresh || !Readable(fn)) return all;
        std::set<std::tuple<Place, WriteKind, const llvm::Type*>> written;
        std::set<Place> freed;
        llvm::SmallPtrSet<const Function*, 8> called;
        auto add = [&](const Write& w) {
            if (written.insert({ w.At, w.Kind, w.Stored }).second) all.Writes.push_back(w);
        };
        for (const auto& block : *fn)
            for (const Instruction& at : block)
            {
                const auto* call = llvm::dyn_cast<llvm::CallBase>(&at);
                if (const auto write = WriteOf(&at))
                {
                    const Value* to = call != nullptr ? call->getArgOperand(0) : at.getOperand(1);
                    if (llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(to, 0))) continue;
                    add(*write);
                    if (write->Kind == WriteKind::Scalar && call == nullptr) IndexPlaces(at.getOperand(0), all.Stamps);
                    else if (write->Kind == WriteKind::Scalar) Watch::Join(all.Stamps, { PlaceOf(call->getArgOperand(1)) });
                    continue;
                }
                if (call == nullptr || llvm::isa<llvm::IntrinsicInst>(call)) continue;
                const Function* callee = call->getCalledFunction();
                if (callee == nullptr) { all.Unknown |= !call->isInlineAsm(); continue; }
                if (IsAllocation(callee)) continue;
                if (IsReleaseCall(call))
                {
                    all.FreesAny = true;
                    if (call->arg_size() > 0)
                        if (const Place gone = PlaceOf(call->getArgOperand(0)); gone.Named() && freed.insert(gone).second)
                            all.Frees.push_back(gone);
                    continue;
                }
                if (IsLibraryCall(callee)) continue;
                if (Readable(callee)) { if (called.insert(callee).second) all.Callees.push_back(callee); continue; }
                for (const Value* argument : call->args())
                {
                    if (!argument->getType()->isPointerTy()) continue;
                    if (llvm::isa<Function>(argument)) { all.Unknown = true; continue; }
                    if (!llvm::isa<llvm::Constant>(argument)
                        && !llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(argument, 0)))
                    {
                        all.FreesAny = true;
                        add({ PlaceOf(argument), WriteKind::Whole, nullptr });
                    }
                }
            }
        return all;
    }

    static bool Contains(const llvm::Type* outer, const llvm::StructType* inner)
    {
        if (outer == inner) return true;
        if (const auto* array = llvm::dyn_cast<llvm::ArrayType>(outer)) return Contains(array->getElementType(), inner);
        const auto* type = llvm::dyn_cast<llvm::StructType>(outer);
        return type != nullptr && std::ranges::any_of(type->elements(), [&](const llvm::Type* t) { return Contains(t, inner); });
    }

    // May this write take the pointer out? `storing`: it stands next to the store, in the same helper.
    static bool Hits(const Write& write, const Watch& watch, bool storing)
    {
        if (watch.Clears && write.Grows) return false;
        const Place& to = write.At;
        const bool pointer = write.Kind == WriteKind::Pointer || write.Kind == WriteKind::Null;
        const bool grows = storing && write.Kind == WriteKind::Fill;
        auto same = [&](const Place& p) { return p.SameSpot(to); };
        if (std::ranges::any_of(watch.Through, same)) return true;
        if (watch.Holding.empty()) return false;
        if (!grows && std::ranges::any_of(watch.Beside, same)) return true;
        // `*out = v` and `b[i] = v` through a bare pointer may hit any spot of a fitting kind.
        if (!to.Named())
        {
            if (pointer) return true;
            if (write.Kind != WriteKind::Whole) return to.Bare && !grows && !write.Stored->isIntegerTy(8);
            if (write.Stored == nullptr) return to.Bare;
        }
        for (const Place& spot : watch.Holding)
        {
            if (!spot.Named() && pointer) return true;
            if (write.Kind == WriteKind::Whole && write.Stored != nullptr && spot.Owner != nullptr
                && Contains(write.Stored, spot.Owner)) return true;
            if (spot.SameSpot(to)) { if (!grows) return true; continue; }
            if (spot.Owner != nullptr && spot.Owner == to.Owner && !grows
                && !(storing && write.Kind == WriteKind::Pointer)) return true;
        }
        return false;
    }

    // Can a call of `callee` end in a write that `Hits`? One answer per function and set of places.
    bool CalleeTakesOut(const Function* callee, const Watch& watch)
    {
        std::vector<Place> key;
        for (const auto* part : { &watch.Holding, &watch.Beside, &watch.Through })
        {
            std::vector<Place> sorted = *part;
            std::sort(sorted.begin(), sorted.end());
            key.insert(key.end(), sorted.begin(), sorted.end());
            key.push_back({ nullptr, 1u + watch.AnyFree + 2u * watch.Clears });
        }
        const int id = watchIds_.try_emplace(std::move(key), (int)watchIds_.size()).first->second;
        llvm::SmallPtrSet<const Function*, 32> seen{ callee };
        llvm::SmallVector<const Function*, 16> work{ callee };
        bool found = false;
        while (!work.empty() && !found)
        {
            const Function* fn = work.pop_back_val();
            if (const auto known = reaches_.find({ fn, id }); known != reaches_.end())
            {
                found = known->second;
                continue;
            }
            const Effects& does = EffectsOf(fn);
            found = seen.size() > kMaxReach || does.Unknown || (watch.AnyFree && does.FreesAny)
                || std::ranges::any_of(does.Writes, [&](const Write& w) { return Hits(w, watch, false); })
                || std::ranges::any_of(does.Frees, [&](const Place& gone) {
                       auto same = [&](const Place& p) { return p.SameSpot(gone); };
                       return std::ranges::any_of(watch.Through, same) || std::ranges::any_of(watch.Holding, same); });
            for (const Function* next : does.Callees)
                if (!found && seen.insert(next).second) work.push_back(next);
        }
        if (found) reaches_[{ callee, id }] = true;
        else for (const Function* fn : seen) reaches_[{ fn, id }] = false;
        return found;
    }

    // Could this address be inside the holding object, or in one that holds the pointer on its way there?
    bool MayBeTarget(const Frame& frame, const Value* address, const Event& event,
                     const llvm::SmallPtrSetImpl<const Value*>& holders)
    {
        const Origins to = OriginsOf(frame, address);
        return to.empty() || std::ranges::any_of(to, [&](const Origin& o) {
            if (o.Kind == Root::Self) return false;
            if (o.Object == event.To.Object || holders.contains(o.Object)) return true;
            return o.Kind != Root::Fresh && (o.Kind != Root::Local || frame.Outer(o.Object)); });
    }

    // The scope-exit release of an owning local: it frees nothing that was stored elsewhere.
    static bool IsScopeEnd(const Value* argument)
    {
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(llvm::getUnderlyingObject(argument, 0));
        return load != nullptr && load->getMetadata(kScopeReleaseMetadata) != nullptr;
    }

    // Does this argument hand over the holding object itself?
    bool PassesTarget(const Frame& frame, const Value* argument, const Event& event,
                      const llvm::SmallPtrSetImpl<const Value*>& holders)
    {
        return argument->getType()->isPointerTy() && std::ranges::any_of(OriginsOf(frame, argument),
            [&](const Origin& o) {
                return o.Kind != Root::Self && (o.Object == event.To.Object || holders.contains(o.Object)); });
    }

    // Was the stored pointer usable, by a call or a read of its spot, before this instruction ran?
    bool UsedBefore(const Event& event, const Instruction* at)
    {
        bool used = false;
        ForEachAfter(event.At, [&](const Instruction* step) {
            const auto* call = llvm::dyn_cast<llvm::CallBase>(step);
            const Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(step);
            const bool uses = call != nullptr
                ? callee == nullptr || (!callee->isIntrinsic() && !IsAllocation(callee) && !IsLibraryCall(callee)
                    && CoreMoveOf(call) == CoreByteMove::None)
                : load != nullptr && !llvm::isa<llvm::AllocaInst>(load->getPointerOperand())
                    && PlaceOf(load->getPointerOperand()).SameSpot(event.Where.Holding.front());
            used |= uses && Reaches(step, at);
            return !used;
        });
        return used;
    }

    bool WritesGuard(const Instruction* at, const Event& event)
    {
        if (event.Guards.empty()) return false;
        Watch guards;
        guards.Through = event.Guards;
        guards.Clears = true;
        if (const auto write = WriteOf(at)) return Hits(*write, guards, false);
        const auto* call = llvm::dyn_cast<llvm::CallBase>(at);
        const Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        // A constructor fills the object it makes: that clears nothing.
        return callee != nullptr && !call->hasStructRetAttr() && !callee->isIntrinsic() && !IsAllocation(callee) && !IsReleaseCall(call)
            && !IsLibraryCall(callee) && !IsDestructor(callee) && Readable(callee) && CalleeTakesOut(callee, guards);
    }

    /*
     * May this instruction, run after the store, take the kept pointer out or end the holding object?
     * `released`: the local is freed already, so the end of the holding object comes too late.
     */
    bool TakesOut(const Frame& frame, const Instruction* at, const Event& event,
                  const llvm::SmallPtrSetImpl<const Value*>& holders, bool released)
    {
        const auto* call = llvm::dyn_cast<llvm::CallBase>(at);
        if (WritesGuard(at, event) && UsedBefore(event, at)) return true;
        if (const auto write = WriteOf(at))
        {
            if (!Hits(*write, event.Where, false)) return false;
            // `st[d] = x; d++;` belongs to the store; `cur = x; run(); done = true;` may end its use.
            if (frame.Site == nullptr && !Hits(*write, event.Where, true) && !UsedBefore(event, at)) return false;
            if (call != nullptr) return MayBeTarget(frame, call->getArgOperand(0), event, holders);
            const auto* store = llvm::cast<llvm::StoreInst>(at);
            return !holders.contains(store->getValueOperand()) && !IsThePointer(frame, store->getValueOperand())
                && MayBeTarget(frame, store->getPointerOperand(), event, holders);
        }
        if (call == nullptr || llvm::isa<llvm::IntrinsicInst>(call) || call->isInlineAsm()) return false;
        if (HoldsUnique(frame) && ReadsUnique(call)) return false;
        const Function* callee = call->getCalledFunction();
        if (callee == nullptr) return true;
        if (IsAllocation(callee) || IsLibraryCall(callee)) return false;
        const bool passed = std::ranges::any_of(call->args(), [&](const llvm::Use& argument) {
            return PassesTarget(frame, argument, event, holders); });
        const bool ends = call->arg_size() > 0 && (IsScopeEnd(call->getArgOperand(0))
            || (HoldsUnique(frame) && IsUniqueDestructorOf(frame, call)));
        if (IsReleaseCall(call)) return passed && !released && !ends;
        if (!Readable(callee))
            return passed || std::ranges::any_of(call->args(), [](const llvm::Use& argument) {
                return llvm::isa<Function>(argument.get()); });
        if ((released || ends) && passed && IsDestructor(callee)) return false;
        for (unsigned i = 0; i < call->arg_size() && i < callee->arg_size(); ++i)
            if (IsThePointer(frame, call->getArgOperand(i)))
                for (const Kept& again : Summarize(callee, i).Stores)
                {
                    // Stored once more in the same object: still there. Another object proves nothing.
                    const bool sameObject = again.Global != nullptr ? again.Global == event.To.Object
                        : again.Argument < call->arg_size()
                            && PassesTarget(frame, call->getArgOperand(again.Argument), event, llvm::SmallPtrSet<const Value*, 1>{});
                    if (sameObject && again.Where.Holding.front().SameSpot(event.Where.Holding.front())) return false;
                }
        if (CalleeTakesOut(callee, event.Where)) return true;
        if (!passed || released) return false;
        Watch gone;
        gone.AnyFree = true;
        return CalleeTakesOut(callee, gone);
    }

    // The holding object was reached by a pointer that this function sets: it may be a short-lived one.
    bool TargetIsSetHere(const Frame& frame, const Event& event)
    {
        if (event.To.Kind == Root::OuterPointer)
        {
            const Value* only = OnlyStoredValue(llvm::cast<llvm::AllocaInst>(event.To.Object));
            if (only == nullptr) return true;
            for (const llvm::User* user : event.To.Object->users())
                if (!llvm::isa<llvm::LoadInst>(user) && !llvm::isa<llvm::StoreInst>(user)
                    && !llvm::isa<llvm::IntrinsicInst>(user)) return true;
            for (const Origin& o : OriginsOf(frame, only))
                if (o.Kind == Root::Local && !frame.Outer(o.Object)) return true;
        }
        if (event.Where.Through.empty()) return false;
        Watch pointers;
        pointers.Through = event.Where.Through;
        for (const auto& block : *frame.Fn)
            for (const Instruction& at : block)
            {
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at))
                {
                    if (Hits({ PlaceOf(store->getPointerOperand()) }, pointers, false)
                        && !IsThePointer(frame, store->getValueOperand())) return true;
                    continue;
                }
                const auto* call = llvm::dyn_cast<llvm::CallBase>(&at);
                if (call == nullptr || llvm::isa<llvm::IntrinsicInst>(call) || IsReleaseCall(call)) continue;
                const Function* callee = call->getCalledFunction();
                // `enter(&app, &l)`: the pointer's own address is handed out.
                for (const Value* argument : call->args())
                    if (argument->getType()->isPointerTy() && !llvm::isa<llvm::LoadInst>(argument)
                        && std::ranges::any_of(pointers.Through, [&](const Place& p) { return p.SameSpot(PlaceOf(argument)); }))
                        return true;
                // The end of an object sets no pointer for later.
                if (callee != nullptr && !IsAllocation(callee) && !IsLibraryCall(callee) && !IsDestructor(callee)
                    && Readable(callee) && CalleeTakesOut(callee, pointers)) return true;
            }
        return false;
    }

    bool IsScopeRelease(const Frame& frame, const Instruction* at) const
    {
        if (HoldsUnique(frame))
            return IsUniqueDestructorOf(frame, llvm::dyn_cast<llvm::CallBase>(at));
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(at);
        return load != nullptr && frame.IsSelfSlot(load->getPointerOperand())
            && load->getMetadata(kScopeReleaseMetadata) != nullptr;
    }

    // The local gave the object up: its slot was rewritten or its owner bit cleared.
    bool LocalGivesUp(const Frame& frame, const Instruction* at)
    {
        if (HoldsUnique(frame))
        {
            if (const auto* write = llvm::dyn_cast<llvm::StoreInst>(at))
                return frame.IsSelfSlot(llvm::getUnderlyingObject(write->getPointerOperand()));
            const auto* call = llvm::dyn_cast<llvm::CallBase>(at);
            if (call == nullptr || IsUniqueDestructorOf(frame, call)) return false;
            if (llvm::isa<llvm::IntrinsicInst>(call) && !llvm::isa<llvm::MemIntrinsic>(call)) return false;
            // Any other callee that is given the slot itself may empty it.
            return std::ranges::any_of(call->args(), [&](const llvm::Use& argument) {
                return argument->getType()->isPointerTy() && frame.IsSelfSlot(llvm::getUnderlyingObject(argument.get())); })
                && !ReadsUnique(call);
        }
        const auto* store = llvm::dyn_cast<llvm::StoreInst>(at);
        if (store == nullptr) return false;
        if (frame.IsSelfSlot(store->getPointerOperand())) return true;
        // A computed bit is a run-time decision: no proof that the local still frees the object.
        const auto* bit = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
        return store->getPointerOperand() == frame.Site->OwnFlag && (bit == nullptr || bit->isZero());
    }

    /*
     * Is the pointer still in `event.Where` when it matters? In a helper that is the return; in the
     * owning function it is the scope-exit release of the local. `returned` narrows the answer to
     * releases on the way to that return.
     */
    bool Survives(const Frame& frame, const Event& event, const llvm::SmallPtrSetImpl<const Value*>& holders,
                  const Instruction* returned = nullptr)
    {
        bool survives = false;
        std::vector<const Instruction*> releases;
        ForEachAfter(event.At, [&](const Instruction* at) {
            if (NeverReturns(at)) return false;
            if (frame.Site == nullptr) survives |= llvm::isa<llvm::ReturnInst>(at);
            else if (IsScopeRelease(frame, at))
            {
                releases.push_back(at);
                survives |= returned == nullptr || Reaches(at, returned);
                return false;
            }
            else return !LocalGivesUp(frame, at);
            return true;
        });
        if (!survives || TargetIsSetHere(frame, event)) return false;
        // A holder returned by value is read before its own cleanup empties it.
        const Instruction* read = nullptr;
        if (returned != nullptr && returned->getOperand(0)->getType()->isAggregateType())
            read = llvm::dyn_cast<Instruction>(returned->getOperand(0));
        // Everything up to the next value of the local counts, on any path.
        auto kept = [&](const Instruction* from, bool released) {
            bool taken = released && HoldsUnique(frame) && PointeeDestructorTakesOut(from, event.Where);
            ForEachAfter(from, [&](const Instruction* at) {
                if (taken || at == read) return false;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(at);
                // A unique local that is moved from is nulled: that is no new value.
                if (store != nullptr && frame.IsSelfSlot(store->getPointerOperand())
                    && !(HoldsUnique(frame) && llvm::isa<llvm::ConstantAggregateZero>(store->getValueOperand()))) return false;
                if (!released && frame.Site != nullptr && IsScopeRelease(frame, at)) return false;
                taken = TakesOut(frame, at, event, holders, released);
                return !taken;
            });
            return !taken;
        };
        return kept(event.At, false)
            && std::ranges::all_of(releases, [&](const Instruction* from) { return kept(from, true); });
    }

    // `int run(move Job* j) { .. j.feed(x); .. }`: the holding object is a `move` parameter that this
    // function frees itself and never hands on.
    bool HolderDiesHere(const Frame& frame, const Event& event)
    {
        const auto* holder = event.To.Kind == Root::Argument && !event.To.Deep
            ? llvm::dyn_cast<llvm::Argument>(event.To.Object) : nullptr;
        if (holder == nullptr) return false;
        const llvm::AllocaInst* slot = nullptr;
        for (const llvm::User* user : holder->users())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && slot == nullptr)
                slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
        if (slot == nullptr) return false;
        for (const auto& block : *holder->getParent())
        {
            const auto* leaves = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
            if (leaves == nullptr || leaves->getReturnValue() == nullptr
                || !leaves->getReturnValue()->getType()->isPointerTy() || !Reaches(event.At, leaves)) continue;
            // One way out that hands the holder on is enough.
            const Origins result = OriginsOf(frame, leaves->getReturnValue());
            if (result.empty() || std::ranges::any_of(result, [&](const Origin& o) { return o.Object == holder; })) return false;
        }
        std::vector<const llvm::LoadInst*> reads;
        for (const llvm::User* user : slot->users())
        {
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user)) { reads.push_back(load); continue; }
            // A hand-over clears the slot; its address in other hands proves nothing.
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getValueOperand() != holder) return false;
        }
        return std::ranges::any_of(reads, [&](const llvm::LoadInst* load) {
            return std::ranges::any_of(load->users(), [&](const llvm::User* user) {
                const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                return call != nullptr && IsReleaseCall(call) && Reaches(event.At, call); }); });
    }

    // Does this number end up in a test or an index?
    static bool IsTested(const Value* number, int depth = 0)
    {
        return depth < 5 && std::ranges::any_of(number->users(), [&](const llvm::User* user) {
            if (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) return gep->getPointerOperand() != number;
            if (llvm::isa<llvm::ICmpInst>(user) || llvm::isa<llvm::BranchInst>(user) || llvm::isa<llvm::SwitchInst>(user)
                || llvm::isa<llvm::SelectInst>(user)) return true;
            return llvm::isa<llvm::CastInst>(user) && IsTested(user, depth + 1); });
    }

    // `have ? cur.v : -1`: the flags, states and indexes tested by the functions that read the spot, or by
    // their callers. Writing one after a use may be how the owner says that the pointer is gone.
    const std::vector<Place>& GuardsOf(const Place& spot)
    {
        const auto [it, fresh] = guards_.try_emplace(spot);
        if (!fresh || !spot.Named()) return it->second;
        auto loadsOf = [&](const Function& fn, auto&& visit) {
            for (const auto& block : fn)
                for (const Instruction& at : block)
                    if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&at);
                        load != nullptr && !llvm::isa<llvm::AllocaInst>(load->getPointerOperand())) visit(load);
        };
        const llvm::Module* module = nullptr;
        for (const auto& [fn, unused] : effects_) { module = fn->getParent(); break; }
        if (module == nullptr) return it->second;
        llvm::SmallPtrSet<const Function*, 16> readers;
        for (const Function& fn : *module)
        {
            if (fn.isDeclaration() || fn.isMaterializable() || !Readable(&fn)) continue;
            loadsOf(fn, [&](const llvm::LoadInst* load) {
                if (load->getType()->isPointerTy() && PlaceOf(load->getPointerOperand()).SameSpot(spot)) readers.insert(&fn); });
        }
        llvm::SmallPtrSet<const Function*, 16> testers = readers;
        for (const Function* fn : readers)
            for (const llvm::User* user : fn->users())
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user)) testers.insert(call->getFunction());
        for (const Function* fn : testers)
            loadsOf(*fn, [&](const llvm::LoadInst* load) {
                if (load->getType()->isIntegerTy() && IsTested(load))
                    if (const Place at = PlaceOf(load->getPointerOperand()); at.Named()) Watch::Join(it->second, { at }); });
        return it->second;
    }

    // Everything besides the spot itself that a store through `address` depends on.
    Watch WatchOf(const Frame& frame, const Value* address)
    {
        Watch watch;
        std::vector<Place> around;
        watch.Holding.push_back(PlaceOf(address, 0, &around));
        Watch::Join(watch.Holding, around);
        const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address);
        for (int hop = 0; gep != nullptr && hop < 8; ++hop, gep = llvm::dyn_cast<llvm::GEPOperator>(gep->getPointerOperand()))
            for (const llvm::Use& index : gep->indices()) IndexPlaces(index, watch.Beside);
        return watch;
    }

    // The counters an array index, or a stamp written next to the pointer, is computed from.
    void IndexPlaces(const Value* index, std::vector<Place>& out, int depth = 0) const
    {
        if (depth > 6) return;
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(index))
        {
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot == nullptr) { Watch::Join(out, { PlaceOf(load->getPointerOperand()) }); return; }
            for (const llvm::User* user : slot->users())
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store != nullptr && store->getPointerOperand() == slot)
                    IndexPlaces(store->getValueOperand(), out, depth + 1);
        }
        else if (llvm::isa<llvm::CastInst>(index) || llvm::isa<llvm::BinaryOperator>(index))
            for (const llvm::Use& operand : llvm::cast<Instruction>(index)->operands()) IndexPlaces(operand, out, depth + 1);
    }

    // Follow the pointer, and every object that comes to hold it, through one function.
    void Follow(const Frame& frame, Tracked seed, const llvm::CallBase* onlyCall, Summary& summary,
                std::vector<Event>& events)
    {
        llvm::SmallPtrSet<const Value*, 32> seen{ seed.V };
        std::vector<Tracked> work{ seed };
        std::vector<Event> found;
        auto push = [&](const Value* v, const Instruction* since, const Watch& inner) {
            if (seen.insert(v).second) work.push_back({ v, since, inner });
        };
        // The later of "the holder got the pointer" and "the holder was stored".
        auto later = [](const Instruction* since, const Instruction* at) -> const Instruction* {
            if (since == nullptr || since == at || Reaches(since, at)) return at;
            return Reaches(at, since) ? since : nullptr;
        };
        auto land = [&](const Instruction* at, const Value* address, Watch where, const Tracked& item) {
            const Instruction* from = later(item.Since, at);
            if (from == nullptr) return;
            where.Join(item.Inner);
            const Origins targets = OriginsOf(frame, address, &where.Through);
            // One possible target that is new or dies with the local: no proof that the pointer outlives it.
            bool outlives = true;
            for (const Origin& to : targets)
                if (to.Kind == Root::Fresh || (to.Kind == Root::Local && !frame.Outer(to.Object)))
                {
                    outlives = false;
                    if (!IsPointerSlot(llvm::dyn_cast<llvm::AllocaInst>(to.Object)))
                        push(to.Object, from, where);
                }
            if (!outlives) return;
            for (const Origin& to : targets)
                if (to.Kind != Root::Self) found.push_back({ from, to, where });
        };
        auto passTo = [&](const llvm::CallBase* call, const Tracked& item) {
            const Function* callee = call->getCalledFunction();
            if (callee == nullptr || callee->isIntrinsic() || IsReleaseCall(call)) return;
            for (unsigned i = 0; i < call->arg_size() && i < callee->arg_size(); ++i)
            {
                if (call->getArgOperand(i) != item.V) continue;
                const Summary kept = Summarize(callee, i);
                for (const Kept& store : kept.Stores)
                {
                    if (store.Global != nullptr)
                    {
                        Watch where = store.Where;
                        where.Join(item.Inner);
                        if (const Instruction* from = later(item.Since, call))
                            found.push_back({ from, { Root::Global, store.Global }, std::move(where) });
                        continue;
                    }
                    if (store.Argument >= call->arg_size()) continue;
                    const Value* address = call->getArgOperand(store.Argument);
                    Watch where = store.Where;
                    // `*param` and `param[i]`: only the caller can name the spot.
                    Watch here = WatchOf(frame, address);
                    if (!where.Holding.front().Named())
                    {
                        here.Holding.front().Element |= where.Holding.front().Element;
                        std::swap(where, here);
                    }
                    // An address that names nothing says nothing about the spot found in the callee.
                    std::erase_if(here.Holding, [](const Place& p) { return !p.Named(); });
                    for (const Value* number : call->args())
                        if (number->getType()->isIntegerTy()) IndexPlaces(number, where.Beside);
                    where.Join(here);
                    land(call, address, std::move(where), item);
                }
                if (kept.ReturnsHolder) push(call, call, {});
                else if (kept.ReturnsPointer && (onlyCall == nullptr || item.Since != nullptr))
                    push(call, item.Since, item.Inner);
            }
        };
        if (onlyCall != nullptr)
        {
            work.clear();
            passTo(onlyCall, seed);
        }
        while (!work.empty() && seen.size() < LLVMBackend::kMaxRetainUses)
        {
            const Tracked item = work.back();
            work.pop_back();
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(item.V);
            if (IsPointerSlot(slot))
            {
                bool onlyTracked = true;
                for (const llvm::User* user : slot->users())
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                        onlyTracked &= store->getPointerOperand() == slot
                            && (seen.contains(store->getValueOperand())
                                || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand()));
                if (!onlyTracked) continue;
            }
            for (const llvm::User* user : item.V->users())
            {
                const auto* at = llvm::dyn_cast<Instruction>(user);
                if (at == nullptr) continue;
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(at))
                {
                    // Only a whole read of the slot carries the pointer on.
                    if (slot != nullptr && load->getType() == slot->getAllocatedType())
                        push(load, item.Since, item.Inner);
                    continue;
                }
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(at))
                {
                    if (store->getValueOperand() != item.V || slot != nullptr) continue;
                    const Value* to = store->getPointerOperand();
                    if (const auto* local = llvm::dyn_cast<llvm::AllocaInst>(to); local != nullptr && !frame.Outer(local))
                        push(local, item.Since, item.Inner);
                    else
                        {
                        Watch where = WatchOf(frame, to);
                        if (frame.Site == nullptr)
                        {
                            Watch::Join(where.Beside, EffectsOf(frame.Fn).Stamps);
                            for (const Write& beside : EffectsOf(frame.Fn).Writes)
                                if (beside.At.Named()
                                    && (beside.At.Owner == nullptr || beside.At.Owner != where.Holding.front().Owner)
                                    && (beside.Kind == WriteKind::Fill || beside.Kind == WriteKind::Scalar))
                                    Watch::Join(where.Beside, { beside.At });
                        }
                        land(store, to, std::move(where), item);
                    }
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(at)) { passTo(call, item); continue; }
                if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(at))
                {
                    if (slot != nullptr) continue;
                    if (frame.Site == nullptr) (item.Since != nullptr ? summary.ReturnsHolder : summary.ReturnsPointer) = true;
                    else if (item.Since != nullptr && Survives(frame, { item.Since, {}, item.Inner }, seen, ret))
                        events.push_back({ item.Since, { Root::Fresh, item.V }, item.Inner });
                    continue;
                }
                const bool samePointer = llvm::isa<llvm::CastInst>(at) || llvm::isa<llvm::PHINode>(at)
                    || llvm::isa<llvm::SelectInst>(at) || llvm::isa<llvm::InsertValueInst>(at)
                    || (llvm::isa<llvm::GetElementPtrInst>(at) && item.Since == nullptr);
                if (samePointer && slot == nullptr && !llvm::isa<llvm::PtrToIntInst>(at))
                    push(at, item.Since, item.Inner);
            }
        }
        for (Event& event : found)
        {
            if (frame.Site != nullptr && HolderDiesHere(frame, event)) continue;
            if (!Survives(frame, event, seen)) continue;
            if (frame.Site != nullptr)
            {
                event.Guards = GuardsOf(event.Where.Holding.front());
                if (!event.Guards.empty() && !Survives(frame, event, seen)) continue;
            }
            events.push_back(event);
        }
    }

    Summary Summarize(const Function* fn, unsigned argument)
    {
        const auto key = std::make_pair(fn, argument);
        if (auto it = summaries_.find(key); it != summaries_.end()) return it->second;
        if (summaryInProgress_.contains(key)) return {};
        if (--summaryBudget_ < 0 || (int)summaryInProgress_.size() > kMaxDepth
            || !Readable(fn) || argument >= fn->arg_size()) return {};
        summaryInProgress_.insert(key);
        Frame frame;
        frame.Fn = fn;
        frame.SelfArgument = (int)argument;
        Summary summary;
        std::vector<Event> events;
        Follow(frame, { fn->getArg(argument), nullptr, {} }, nullptr, summary, events);
        for (const Event& event : events)
        {
            Kept kept{ event.To.Kind == Root::Global ? event.To.Object : nullptr, 0, event.Where };
            if (kept.Global == nullptr) kept.Argument = llvm::cast<llvm::Argument>(event.To.Object)->getArgNo();
            const auto known = std::ranges::find_if(summary.Stores, [&](const Kept& k) {
                return k.Global == kept.Global && k.Argument == kept.Argument
                    && k.Where.Holding.front().Key() == kept.Where.Holding.front().Key(); });
            if (known == summary.Stores.end()) summary.Stores.push_back(kept);
            else known->Where.Join(kept.Where);
        }
        summaryInProgress_.erase(key);
        // An answer cut short by a call cycle is kept too: it can only miss a store, and a clique stays linear.
        summaries_.emplace(key, summary);
        return summary;
    }

    std::string Describe(const Place& where) const
    {
        if (where.Owner != nullptr)
            for (const auto& [name, data] : backend_.dataStructures)
                if (data.StructType == where.Owner && data.StructFields.size() == where.Owner->getNumElements()
                    && where.Field < data.StructFields.size())
                    return std::format("'{}'", data.StructFields[where.Field].VariableName);
        if (where.Variable != nullptr && llvm::isa<llvm::GlobalVariable>(where.Variable))
            return std::format("'{}'", where.Variable->getName().str());
        return {};
    }
};

bool LLVMBackend::RawPointerStoreAnalysis::Refuses(RawPointerStoreSite& site)
{
    const auto* argument = llvm::dyn_cast_or_null<Instruction>(static_cast<Value*>(site.Argument));
    if (argument == nullptr) return false;
    // The call that takes this read of the local (a base-class view of it is one cast further).
    const llvm::CallBase* call = nullptr;
    const Value* passed = argument;
    for (int hop = 0; hop < 3 && call == nullptr; ++hop)
    {
        const Value* view = nullptr;
        for (const llvm::User* user : passed->users())
        {
            if (const auto* candidate = llvm::dyn_cast<llvm::CallBase>(user)) { call = candidate; break; }
            if (llvm::isa<llvm::CastInst>(user) || llvm::isa<llvm::GetElementPtrInst>(user)) view = user;
        }
        if (call == nullptr && (passed = view) == nullptr) return false;
    }
    if (call == nullptr) return false;
    Frame frame;
    frame.Fn = call->getFunction();
    frame.Site = &site;
    summaryBudget_ = kMaxSummaries;
    Summary unused;
    std::vector<Event> events;
    Follow(frame, { passed, nullptr, {} }, call, unused, events);
    if (site.InMainBody) std::erase_if(events, [](const Event& event) { return event.To.Kind == Root::Global; });
    if (events.empty()) return false;
    site.PlaceName = Describe(events.front().Where.Holding.front());
    return true;
}

void LLVMBackend::RecordOwningLocalRawStoreArg(const std::string& functionName,
        const FunctionSymbol& callee, size_t paramIndex, unsigned llvmIndex, const NamedVariable& arg)
{
    if (callee.IsCxx || callee.IsCInteropDeclaration || arg.Primary == nullptr
        || !llvm::isa<llvm::Instruction>(arg.Primary)) return;
    auto site = std::make_shared<RawPointerStoreSite>();
    site->Argument = arg.Primary;
    site->Slot = arg.Storage;
    site->UniqueSlot = IsCoreUniqueType(arg.TypeAndValue.TypeName);
    if (const NamedVariable* decl = FindVariableByStorage(arg.Storage); decl != nullptr && !site->UniqueSlot)
        site->OwnFlag = decl->OwnFlag;

    // Every local of an enclosing scope outlives this one; the function's own by-value parameters
    // do so only for a local of a nested block.
    size_t depth = 0;
    for (auto frame = stackNamedVariable.rbegin(); frame != stackNamedVariable.rend(); ++frame, ++depth)
    {
        const bool here = std::any_of(frame->namedVariable.begin(), frame->namedVariable.end(),
            [&](const auto& entry) { return entry.second.Storage == arg.Storage; });
        if (here)
        {
            size_t outward = 0;
            for (auto outer = frame; outer != stackNamedVariable.rend(); ++outer, ++outward)
            {
                if (outer != frame)
                    for (const auto& [name, local] : outer->namedVariable)
                        if (local.Storage != nullptr) site->OuterStorage.insert(local.Storage);
                if (outer->isFunction)
                {
                    site->InMainBody = outward == 0 && builder->GetInsertBlock() != nullptr
                        && builder->GetInsertBlock()->getParent()->getName() == "main";
                    if (outward > 0)
                        for (const auto& [name, param] : outer->functionArgument)
                            if (!param.TypeAndValue.Pointer && param.Storage != nullptr)
                                site->OuterStorage.insert(param.Storage);
                    break;
                }
            }
            break;
        }
        if (frame->isFunction) break;
    }
    owningLocalBorrowingHelperArgs_.push_back({
        callee.Function, llvmIndex, functionName,
        callee.Parameters[paramIndex].VariableName, arg.CallerName,
        sourceFileName, currentLine, currentColumn, nullptr, nullptr, nullptr,
        !expectedError.empty() && expectedError != fileScopeExpectedError_ ? activeExpectScope_ : 0,
        std::move(site) });
}

// The unique<T> variable an argument was read from: `x`, `x.get()`, `&*x`, or `(N*)x`, whose `get`
// reads a temporary copy of the variable.
const llvm::Value* LLVMBackend::UniqueVariableReadBy(const llvm::Value* argument) const
{
    const auto* read = llvm::dyn_cast_or_null<llvm::LoadInst>(argument);
    if (const auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(argument))
    {
        if (!IsCoreUniqueRawGetter(CoreUniqueMethod(call))) return nullptr;
        const llvm::Value* from = call->getArgOperand(0);
        if (FindVariableByStorage(from) != nullptr) return from;
        const llvm::StoreInst* only = nullptr;
        for (const llvm::User* user : from->users())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (only != nullptr || store->getPointerOperand() != from) return nullptr;
                only = store;
            }
        read = only != nullptr ? llvm::dyn_cast<llvm::LoadInst>(only->getValueOperand()) : nullptr;
    }
    return read != nullptr && read->getType()->isStructTy() ? read->getPointerOperand() : nullptr;
}

// A `unique` local gets the raw-store analysis alone: it still goes into a borrowing container.
bool LLVMBackend::RecordUniqueLocalRawStoreArg(const std::string& functionName,
        const FunctionSymbol& callee, size_t paramIndex, const NamedVariable& arg)
{
    const llvm::Value* slot = UniqueVariableReadBy(arg.Primary);
    const NamedVariable* local = slot != nullptr ? FindVariableByStorage(slot) : nullptr;
    if (local == nullptr || !IsCoreUniqueType(local->TypeAndValue.TypeName)) return false;
    if (arg.IsExplicitMove || !IsBarePointerParameter(callee.Parameters[paramIndex])) return true;
    NamedVariable owner = *local;
    if (owner.CallerName.empty()) owner.CallerName = local->TypeAndValue.VariableName;
    // `keep(x)` reads the struct; its lowering handed the callee the `get` made for that read.
    owner.Primary = arg.Primary;
    if (llvm::isa<llvm::LoadInst>(arg.Primary))
    {
        const auto lowered = uniqueReadGetters_.find(arg.Primary);
        if (lowered == uniqueReadGetters_.end() || lowered->second == nullptr) return true;
        owner.Primary = lowered->second;
    }
    if (const auto index = CFlatParameterLLVMIndex(callee, (unsigned)paramIndex);
        index.has_value() && IsRawStoreOwningLocal(owner))
        RecordOwningLocalRawStoreArg(functionName, callee, paramIndex, *index, owner);
    return true;
}

bool LLVMBackend::RecordConstructorRawStoreArg(const std::string& functionName,
        const FunctionSymbol& callee, size_t paramIndex, const NamedVariable& arg)
{
    const auto* read = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
    if (read == nullptr || arg.Storage != nullptr || arg.CallerName.empty() || arg.IsExplicitMove) return false;
    const NamedVariable* local = FindVariableByStorage(read->getPointerOperand());
    if (local == nullptr || !IsBarePointerParameter(callee.Parameters[paramIndex])) return true;
    NamedVariable owner = *local;
    owner.CallerName = arg.CallerName;
    owner.Primary = arg.Primary;
    if (const auto index = CFlatParameterLLVMIndex(callee, (unsigned)paramIndex);
        index.has_value() && IsProvenOwningNamedLocal(owner))
    {
        RecordOwningLocalRawStoreArg(functionName, callee, paramIndex, *index, owner);
        if (!owningLocalBorrowingHelperArgs_.empty() && owningLocalBorrowingHelperArgs_.back().RawStore != nullptr)
            owningLocalBorrowingHelperArgs_.back().RawStore->IsConstructor = true;
    }
    return true;
}

bool LLVMBackend::OwningLocalRawStoreRefuses(const OwningLocalBorrowingHelperArg& entry)
{
    if (rawPointerStores_ == nullptr) rawPointerStores_ = std::make_shared<RawPointerStoreAnalysis>(*this);
    if (!rawPointerStores_->Refuses(*entry.RawStore)) return false;
    // A helper that adds to a borrowing container has its own refusal.
    if (!entry.RawStore->IsConstructor)
    {
        const auto sink = BorrowingContainerSinkSummaryForParameter(entry.Callee, entry.ParamIndex);
        if (sink.ReachesSink() || sink.BudgetExhausted) return false;
    }
    return true;
}

void LLVMBackend::ReportOwningLocalRawStore(const OwningLocalBorrowingHelperArg& entry)
{
    const std::string functionName = SpellFunctionSymbol(*this, entry.FunctionName);
    const std::string& place = entry.RawStore->PlaceName;
    if (place.empty())
        LogErrorMessage(
            "call to '{}': '{}' still owns the object it was given, and frees it when it goes out of "
            "scope - but the helper keeps parameter '{}' in memory that lives longer, so the kept "
            "pointer would dangle. Pass the new object directly instead of naming it, or declare "
            "parameter '{}' as 'move' and call '{}(move {})'.",
            { functionName, entry.ArgumentName, entry.ParameterName, entry.ParameterName,
              functionName, entry.ArgumentName });
    else
        LogErrorMessage(
            "call to '{}': '{}' still owns the object it was given, and frees it when it goes out of "
            "scope - but the helper keeps parameter '{}' in {}, which lives longer, so the kept "
            "pointer would dangle. Pass the new object directly instead of naming it, or declare "
            "parameter '{}' as 'move' and call '{}(move {})'.",
            { functionName, entry.ArgumentName, entry.ParameterName, place, entry.ParameterName,
              functionName, entry.ArgumentName });
}
