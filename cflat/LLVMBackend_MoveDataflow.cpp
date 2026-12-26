#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/IR/IRBuilder.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
#include "TypeMangling.h"
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Analysis/PostDominators.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/COFFImportFile.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/JSON.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticHandler.h>
#pragma warning(pop)
#include <antlr4-runtime.h>

#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace
{
    struct ConstLevelKey
    {
        const llvm::Value* Value = nullptr;
        int Depth = 0;
        bool Stored = false;
        std::string InputName;

        bool operator==(const ConstLevelKey&) const = default;
    };

    struct ConstLevelKeyHash
    {
        size_t operator()(const ConstLevelKey& key) const
        {
            size_t hash = std::hash<const llvm::Value*>{}(key.Value);
            hash ^= std::hash<int>{}(key.Depth) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.Stored) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            hash ^= std::hash<std::string>{}(key.InputName) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
            return hash;
        }
    };

    struct ConstLevelResult
    {
        uint32_t Levels = 0;
        std::string Name;
    };

    // Per-query memo for ValueConstLevels / StoredConstLevels / FindConstWriteCause; FindConstWriteCause re-enters
    // the level walks at depth 0, so without it nested ?: joins are walked exponentially (dropped when the query returns).
    struct ConstAnalysisContext
    {
        const LLVMBackend* Backend = nullptr;
        // An entry without a value is a walk still in progress: re-entering it reads as no const level.
        std::unordered_map<ConstLevelKey, std::optional<ConstLevelResult>, ConstLevelKeyHash> Levels;
        // The same for FindConstWriteCause: an entry without a value reads as no cause.
        std::unordered_map<const llvm::Value*, std::optional<LLVMBackend::ConstWriteCause>> Causes;
    };

    constexpr int kConstAnalysisMaxDepth = 128;

    thread_local ConstAnalysisContext* activeConstAnalysis = nullptr;

    // Empties a table for reuse; a large one is replaced so the next clear stays cheap.
    template <class Table>
    void ResetConstAnalysisTable(Table& table)
    {
        if (table.empty()) return;
        if (table.bucket_count() > 256) table = Table();
        else table.clear();
    }

    // The outermost scope on a thread reuses one context: an MSVC hash table allocates even when
    // empty, and every const query opens a scope. A scope for another backend nested inside it
    // gets its own.
    class ConstAnalysisScope
    {
        std::optional<ConstAnalysisContext> local_;
        ConstAnalysisContext* previous_ = nullptr;
        bool installed_ = false;
        bool usesSpare_ = false;

        static ConstAnalysisContext& Spare()
        {
            thread_local ConstAnalysisContext spare;
            return spare;
        }
        static bool& SpareInUse()
        {
            thread_local bool inUse = false;
            return inUse;
        }

    public:
        explicit ConstAnalysisScope(const LLVMBackend* backend)
        {
            if (activeConstAnalysis != nullptr && activeConstAnalysis->Backend == backend) return;
            ConstAnalysisContext* context;
            if (!SpareInUse())
            {
                SpareInUse() = true;
                usesSpare_ = true;
                context = &Spare();
            }
            else context = &local_.emplace();
            context->Backend = backend;
            previous_ = activeConstAnalysis;
            activeConstAnalysis = context;
            installed_ = true;
        }

        ~ConstAnalysisScope()
        {
            if (!installed_) return;
            activeConstAnalysis = previous_;
            if (!usesSpare_) return;
            ConstAnalysisContext& spare = Spare();
            spare.Backend = nullptr;
            ResetConstAnalysisTable(spare.Levels);
            ResetConstAnalysisTable(spare.Causes);
            SpareInUse() = false;
        }

        ConstAnalysisScope(const ConstAnalysisScope&) = delete;
        ConstAnalysisScope& operator=(const ConstAnalysisScope&) = delete;

        ConstAnalysisContext& Query() const { return *activeConstAnalysis; }
    };
}

#if defined(__APPLE__)
// Step 3 (macOS self-contained link): harvest libSystem's exported symbols from
// the live dyld shared cache to synthesize a linker stub, so -o needs no SDK.
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <cstring>
#include <sys/sysctl.h>
#endif

// ---- Definitions moved out of LLVMBackend.h (MoveDataflow) ----

void LLVMBackend::RecordMoveEvent(movedf::EventKind kind, const std::string& name,
                         const std::string& field, int line, int col)
{
        if (name.empty()) return;
        if (!builder) return;
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        if (!bb || !bb->getParent()) return;
        movedf::Event event{ bb, kind, name, field, line, col };
        auto ip = builder->GetInsertPoint();
        if (ip != bb->begin()) event.anchor = &*std::prev(ip);
        moveEventLog_[bb->getParent()].push_back(std::move(event));
    }

void LLVMBackend::RecordMoveKill(const std::string& name)
{ RecordMoveEvent(movedf::EventKind::KillWhole, name, "", 0, 0); }

void LLVMBackend::RecordMoveKillField(const std::string& name, const std::string& field)
{ RecordMoveEvent(movedf::EventKind::KillField, name, field, 0, 0); }

void LLVMBackend::RecordMoveGenRevive(const std::string& name)
{ RecordMoveEvent(movedf::EventKind::GenReviveWhole, name, "", 0, 0); }

void LLVMBackend::RecordMoveGenReviveField(const std::string& name, const std::string& field)
{ RecordMoveEvent(movedf::EventKind::GenReviveField, name, field, 0, 0); }

void LLVMBackend::RecordMoveGenBind(const std::string& name)
{ RecordMoveEvent(movedf::EventKind::GenBind, name, "", 0, 0); RecordNullClear(name); }

void LLVMBackend::RecordMoveUse(const std::string& name, const std::string& field, int line, int col)
{ RecordMoveEvent(movedf::EventKind::Use, name, field, line, col); }

void LLVMBackend::RecordNullEvent(nulldf::EventKind kind, const std::string& name,
                                  int line, int col, bool pointeeMove, bool joinConsumed,
                                  llvm::Value* readStorage, llvm::Value* readValue)
{
        if (name.empty() || !builder) return;
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        if (!bb || !bb->getParent()) return;
        nulldf::Event event{ bb, kind, name, line, col, pointeeMove, joinConsumed,
                             readStorage, readValue };
        auto ip = builder->GetInsertPoint();
        if (ip != bb->begin()) event.anchor = &*std::prev(ip);
        if (kind == nulldf::EventKind::SetNull)
            if (auto it = indirectNullRoots_.find(name); it != indirectNullRoots_.end())
            {
                // Held until the statement ends, so the statement's own drop / store of the moved
                // value is not taken for a re-initialization (FlushIndirectNullSets).
                event.indirect = true;
                event.rootStorage = it->second;
                pendingIndirectNullSets_.push_back({ bb->getParent(), std::move(event), indirectNullSetSeq_++ });
                return;
            }
        if (kind == nulldf::EventKind::ClearNull)
            std::erase_if(pendingIndirectNullSets_, [&](const auto& pending) {
                const std::string& key = pending.second.name;
                return pending.first == bb->getParent() && key.starts_with(name)
                    && (key.size() == name.size() || key[name.size()] == '.' || key[name.size()] == '[');
            });
        nullEventLog_[bb->getParent()].push_back(std::move(event));
    }

void LLVMBackend::FlushIndirectNullSets()
{
        if ((pendingIndirectNullSets_.empty() && fieldMoveSites_.empty()) || !builder) return;
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        if (!bb || !bb->getParent()) return;
        auto ip = builder->GetInsertPoint();
        const llvm::Instruction* anchor = ip != bb->begin() ? &*std::prev(ip) : nullptr;
        // A move-sink field mark starts its clobber window here too, past its own sink call.
        for (auto& site : fieldMoveSites_)
        {
            if (!site.pending || site.function != bb->getParent()) continue;
            site.pending = false;
            auto log = moveEventLog_.find(site.function);
            if (log == moveEventLog_.end() || site.eventIndex >= log->second.size()) continue;
            movedf::Event& kill = log->second[site.eventIndex];
            kill.block = bb;
            kill.anchor = anchor;
            kill.anchored = true;
        }
        std::erase_if(pendingIndirectNullSets_, [&](auto& pending) {
            if (pending.first != bb->getParent()) return false;
            pending.second.block = bb;
            pending.second.anchor = anchor;
            nullEventLog_[bb->getParent()].push_back(std::move(pending.second));
            return true;
        });
    }

void LLVMBackend::NoteIndirectConsumeDestination(const NamedVariable& dest)
{
        if (pendingIndirectNullSets_.empty() || !builder || !builder->GetInsertBlock()) return;
        const llvm::Function* F = builder->GetInsertBlock()->getParent();
        // Only a field of a plain struct local is provably distinct, unless its address escapes.
        const NamedVariable* root = nullptr;
        if (!dest.IsElementAccess && !dest.FieldPathThroughPointer && !dest.FieldPathRoot.empty())
            for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
            {
                if (frame.FindVisibleArgument(dest.FieldPathRoot) != nullptr) break;
                if (auto* it = frame.FindVisibleLocal(dest.FieldPathRoot))
                {
                    root = &(*it);
                    break;
                }
            }
        const bool distinct = root != nullptr && !root->TypeAndValue.Pointer && !root->IsStaticLocal
            && !root->IsAliasBorrow && !root->TypeAndValue.IsAlias && !root->AddressEscaped;
        std::erase_if(pendingIndirectNullSets_, [&](auto& pending) {
            if (pending.first != F) return false;
            if (!distinct) return true;
            pending.second.destinationRoots.push_back(dest.FieldPathRoot);
            return false;
        });
    }

std::pair<llvm::BasicBlock*, const llvm::Instruction*> LLVMBackend::InsertAnchor() const
{
        if (!builder || !builder->GetInsertBlock()) return {};
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        auto ip = builder->GetInsertPoint();
        return { bb, ip != bb->begin() ? &*std::prev(ip) : nullptr };
}

void LLVMBackend::DropIndirectNullSetsBefore(uint64_t seq,
                                             std::pair<llvm::BasicBlock*, const llvm::Instruction*> from)
{
        if ((pendingIndirectNullSets_.empty() && fieldMoveSites_.empty()) || !builder
            || !builder->GetInsertBlock())
            return;
        llvm::Function* F = builder->GetInsertBlock()->getParent();
        // The same later call re-initializes a pending indirect move-sink mark: the field is live.
        movedf::Event window;
        window.block = from.first;
        window.anchor = from.second;
        std::erase_if(fieldMoveSites_, [&](const FieldMoveSite& site) {
            if (!site.pending || site.function != F || site.seq >= seq || from.first == nullptr) return false;
            auto log = moveEventLog_.find(F);
            if (log == moveEventLog_.end() || site.eventIndex >= log->second.size()) return false;
            movedf::Event& kill = log->second[site.eventIndex];
            if (kill.kind != movedf::EventKind::KillField || !kill.clobberable || kill.direct) return false;
            movedf::ReachQuery query(kill.root, kill.direct, kill.movedAddress);
            auto clobbers = [&](const llvm::Instruction& inst) { return query.Clobbers(inst); };
            if (!movedf::ClobberedOnEveryPath(window, builder->GetInsertBlock(), builder->GetInsertPoint(), clobbers))
                return false;
            kill.kind = movedf::EventKind::GenReviveField;
            for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
            {
                auto* it = frame.FindVisibleLocal(kill.name);
                NamedVariable* binding = it != nullptr ? &(*it) : nullptr;
                if (binding == nullptr)
                    if (auto* arg = frame.FindVisibleArgument(kill.name))
                        binding = &(*arg);
                if (binding == nullptr) continue;
                binding->MovedFields.erase(kill.field);
                break;
            }
            return true;
        });
        std::erase_if(pendingIndirectNullSets_, [&](const auto& pending) {
            return pending.first == F && pending.seq < seq;
        });
    }

void LLVMBackend::DropIndirectNullSets(const llvm::Function* F)
{
        std::erase_if(pendingIndirectNullSets_, [&](const auto& pending) { return pending.first == F; });
        std::erase_if(fieldMoveSites_, [&](const FieldMoveSite& site) { return site.function == F; });
        expressionEntrySeqs_.erase(F);
        lastEntrySeqNote_ = {};
    }

void LLVMBackend::NoteExpressionEntrySeq(const void* startToken, uint64_t seq)
{
        if (startToken == nullptr || !builder || !builder->GetInsertBlock()) return;
        const llvm::Function* fn = builder->GetInsertBlock()->getParent();
        // A repeat of the last note with no smaller seq changes nothing.
        if (lastEntrySeqNote_.fn == fn && lastEntrySeqNote_.token == startToken
            && seq >= lastEntrySeqNote_.seq)
            return;
        auto& seqs = expressionEntrySeqs_[fn];
        // The smallest wins: a re-parse of the same operand later in the statement must not
        // move its start past a consume the operand itself performed.
        auto [it, inserted] = seqs.try_emplace(startToken, seq);
        if (!inserted) it->second = std::min(it->second, seq);
        lastEntrySeqNote_ = { fn, startToken, it->second };
    }

std::optional<uint64_t> LLVMBackend::ExpressionEntrySeq(const void* startToken) const
{
        if (startToken == nullptr || !builder || !builder->GetInsertBlock()) return std::nullopt;
        auto fn = expressionEntrySeqs_.find(builder->GetInsertBlock()->getParent());
        if (fn == expressionEntrySeqs_.end()) return std::nullopt;
        auto it = fn->second.find(startToken);
        if (it == fn->second.end()) return std::nullopt;
        return it->second;
    }

void LLVMBackend::RecordNullSet(const std::string& name, bool pointeeMove, bool joinConsumed)
{ RecordNullEvent(nulldf::EventKind::SetNull, name, 0, 0, pointeeMove, joinConsumed); }

void LLVMBackend::RecordNullClear(const std::string& name)
{ RecordNullEvent(nulldf::EventKind::ClearNull, name, 0, 0); }

void LLVMBackend::RecordNullEscape(const std::string& name)
{ RecordNullEvent(nulldf::EventKind::Escape, name, 0, 0); }

void LLVMBackend::RecordNullRead(const std::string& name, llvm::Value* storage, llvm::Value* value)
{ RecordNullEvent(nulldf::EventKind::Read, name, 0, 0, false, false, storage, value); }

void LLVMBackend::RecordNullDeref(const std::string& name, int line, int col)
{ RecordNullEvent(nulldf::EventKind::Deref, name, line, col); }

void LLVMBackend::DiscardNullDerefEvents(llvm::Function* F)
{
        if (F) nullEventLog_.erase(F);
        DropIndirectNullSets(F);
    }

/*
 * An expect_error block swallows the diagnostic and compilation CONTINUES, so a function body
 * abandoned mid-emission stays in the module with unterminated blocks. Every later CFG walk
 * (movedf/nulldf ComputeRpoIndex calls llvm::succ_begin, which dereferences the terminator) and
 * the module verifier then see malformed IR. Close each open block with `unreachable` and drop
 * the function's pending analysis logs - the swallowed diagnostic already answered them.
 */
bool LLVMBackend::SealAbandonedFunction(llvm::Function* F)
{
        if (F == nullptr || F->isDeclaration()) return false;
        bool sealed = false;
        for (auto& BB : *F)
            if (cflat_llvm::GetTerminatorOrNull(&BB) == nullptr)
            {
                new llvm::UnreachableInst(*context, &BB);
                sealed = true;
            }
        moveEventLog_.erase(F);
        nullEventLog_.erase(F);
        DropIndirectNullSets(F);
        pendingReturnDangleChecks_.erase(F);
        endedOwners_.erase(F);
        pendingNullIfaceDispatch_.erase(F);
        return sealed;
    }

/*
 * A sealed body is dead but not removable: an outer abandoned body may already call it, and a
 * FunctionSymbol elsewhere may hold the pointer, so erasing it would dangle. Rename it out of the
 * way and drop its registrations instead - the symbol is then free for a later good emission, and
 * the renamed remnant is unreachable internal code the optimizer drops.
 */
void LLVMBackend::DiscardAbandonedFunction(llvm::Function* F)
{
        if (F == nullptr || F->isDeclaration()) return;
        std::string mangled = F->getName().str();
        for (auto& entry : functionTable)
        {
            auto& syms = entry.second;
            syms.erase(std::remove_if(syms.begin(), syms.end(),
                [F](const FunctionSymbol& sym) { return sym.Function == F; }), syms.end());
        }
        functionBodyOrigin_.erase(mangled);
        F->setName(mangled + ".abandoned");
        F->setLinkage(llvm::Function::InternalLinkage);
    }

// Sizes of the three per-function pending logs, so an abandoned region can rewind to them.
LLVMBackend::PendingAnalysisMark LLVMBackend::MarkPendingAnalyses(llvm::Function* F) const
{
        PendingAnalysisMark mark;
        if (F == nullptr) return mark;
        auto nullIt = nullEventLog_.find(F);
        if (nullIt != nullEventLog_.end()) mark.nullEvents = nullIt->second.size();
        auto dangleIt = pendingReturnDangleChecks_.find(F);
        if (dangleIt != pendingReturnDangleChecks_.end()) mark.returnDangleChecks = dangleIt->second.size();
        auto ifaceIt = pendingNullIfaceDispatch_.find(F);
        if (ifaceIt != pendingNullIfaceDispatch_.end()) mark.nullIfaceDispatch = ifaceIt->second.size();
        return mark;
    }

void LLVMBackend::RewindPendingAnalyses(llvm::Function* F, const PendingAnalysisMark& mark)
{
        if (F == nullptr) return;
        // Only ever shrinks: a log that somehow got smaller is left alone rather than grown.
        auto rewind = [](auto& table, llvm::Function* fn, size_t keep) {
            auto it = table.find(fn);
            if (it == table.end()) return;
            if (it->second.size() > keep) it->second.resize(keep);
            if (it->second.empty()) table.erase(it);
        };
        rewind(nullEventLog_, F, mark.nullEvents);
        DropIndirectNullSets(F);
        rewind(pendingReturnDangleChecks_, F, mark.returnDangleChecks);
        rewind(pendingNullIfaceDispatch_, F, mark.nullIfaceDispatch);
    }

void LLVMBackend::RunNullDerefDataflow(llvm::Function* F)
{
        if (!F) return;
        // Prove F never returns BEFORE anything can throw, so a wrapper like
        // `void die() { printf(...); exit(1); }` is known by the time its callers are analyzed.
        // Order-dependent, and never in the false-positive direction: proving a wrapper noreturn
        // can only suppress a report or sharpen control dependence into a correct one.
        if (nulldf::FunctionNeverReturns(F, &provenNoReturn_)) provenNoReturn_.insert(F);
        DropIndirectNullSets(F);
        auto it = nullEventLog_.find(F);
        if (it == nullEventLog_.end()) return;
        std::vector<nulldf::Event> events = std::move(it->second);
        nullEventLog_.erase(it);

        const char* off = std::getenv("CFLAT_NULL_DF_OFF");
        if (off && off[0] != '\0') return;

        auto diverged = nulldf::AnalyzeFunction(F, events, &provenNoReturn_);
        if (diverged.empty()) return;
        const nulldf::Divergence* earliest = nullptr;
        for (const auto& d : diverged)
            if (!earliest || d.line < earliest->line ||
                (d.line == earliest->line && d.col < earliest->col))
                earliest = &d;
        SetSourceLocation(earliest->line, earliest->col);
        if (earliest->pointeeMove)
            LogError(std::format("pointee of '{}' was moved", earliest->name));
        else
            LogError(std::format(
                "dereference of moved variable '{}' (it is null after the move)", earliest->name));
    }

static std::vector<llvm::StoreInst*> StoresReachingLoadLinear(llvm::LoadInst* load,
                                                              llvm::AllocaInst* slot)
{
        std::vector<llvm::StoreInst*> stores;
        if (load == nullptr || slot == nullptr) return stores;
        std::unordered_set<const llvm::StoreInst*> seenStores;
        auto nearestStore = [&](llvm::BasicBlock* block, llvm::Instruction* before) {
            auto current = before != nullptr ? before->getIterator() : block->end();
            while (current != block->begin())
            {
                --current;
                auto* store = llvm::dyn_cast<llvm::StoreInst>(&*current);
                if (store != nullptr
                    && store->getPointerOperand()->stripPointerCasts() == slot)
                {
                    if (seenStores.insert(store).second) stores.push_back(store);
                    return true;
                }
            }
            return false;
        };

        std::vector<std::pair<llvm::BasicBlock*, llvm::Instruction*>> pending;
        std::unordered_set<const llvm::BasicBlock*> visited;
        if (!nearestStore(load->getParent(), load))
            for (llvm::BasicBlock* predecessor : llvm::predecessors(load->getParent()))
                pending.emplace_back(predecessor, nullptr);
        for (size_t i = 0; i < pending.size(); ++i)
        {
            auto [block, before] = pending[i];
            if (block == nullptr || !visited.insert(block).second) continue;
            if (!nearestStore(block, before))
                for (llvm::BasicBlock* predecessor : llvm::predecessors(block))
                    pending.emplace_back(predecessor, nullptr);
        }
        return stores;
}

static bool RefineStoresByCorrelatedBranches(
    llvm::LoadInst* load, llvm::AllocaInst* slot,
    std::vector<llvm::StoreInst*>& stores)
{
        stores.clear();
        if (load == nullptr || slot == nullptr) return true;
        constexpr size_t kNodeBudget = 4096;
        size_t visitedNodes = 0;
        bool exhausted = false;
        struct BranchFact
        {
            const llvm::Value* Condition = nullptr;
            bool Truth = false;
            const llvm::ICmpInst* Comparison = nullptr;
            bool ComparisonTruth = false;
        };
        std::unordered_set<const llvm::BasicBlock*> path;
        std::unordered_set<const llvm::StoreInst*> seenStores;
        std::vector<BranchFact> branchFacts;
        std::unordered_map<const llvm::Value*, unsigned> storeCountBySlot;
        auto storesToSlot = [&](const llvm::Value* alloca) {
            auto [it, inserted] = storeCountBySlot.emplace(alloca, 0);
            // A slot whose address escapes (a call, a stored or derived pointer) may change under
            // any instruction: never stable, whatever its direct store count.
            if (inserted)
                for (const llvm::User* user : alloca->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == alloca
                        && store->getValueOperand() != alloca)
                        continue;
                    if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                        intrinsic != nullptr
                        && (intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_declare
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_value
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_start
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_end))
                        continue;
                    it->second = 2;
                    return it->second;
                }
            if (inserted)
                for (const llvm::BasicBlock& basicBlock : *load->getFunction())
                    for (const llvm::Instruction& instruction : basicBlock)
                        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                            store != nullptr
                            && store->getPointerOperand()->stripPointerCasts() == alloca)
                            ++it->second;
            return it->second;
        };
        auto sameStableLoad = [&](const llvm::Value* left, const llvm::Value* right) {
            if (left == right) return true;
            auto* leftLoad = llvm::dyn_cast<llvm::LoadInst>(left);
            auto* rightLoad = llvm::dyn_cast<llvm::LoadInst>(right);
            if (leftLoad == nullptr || rightLoad == nullptr) return false;
            const llvm::Value* leftSlot = leftLoad->getPointerOperand()->stripPointerCasts();
            const llvm::Value* rightSlot = rightLoad->getPointerOperand()->stripPointerCasts();
            if (leftSlot != rightSlot || !llvm::isa<llvm::AllocaInst>(leftSlot)) return false;
            return storesToSlot(leftSlot) == 1;
        };
        auto equivalentCompareOperands = [&](const llvm::ICmpInst* left,
                                             const llvm::ICmpInst* right) {
            return left != nullptr && right != nullptr
                && sameStableLoad(left->getOperand(0), right->getOperand(0))
                && sameStableLoad(left->getOperand(1), right->getOperand(1));
        };
        auto addBranchFact = [&](llvm::BranchInst* branch, llvm::BasicBlock* successor) {
            if (branch == nullptr || !branch->isConditional()
                || branch->getSuccessor(0) == branch->getSuccessor(1))
                return true;
            BranchFact fact;
            fact.Condition = branch->getCondition();
            fact.Truth = branch->getSuccessor(0) == successor;
            fact.Comparison = llvm::dyn_cast<llvm::ICmpInst>(fact.Condition);
            fact.ComparisonTruth = fact.Truth;
            if (auto* inverted = llvm::dyn_cast<llvm::BinaryOperator>(fact.Condition);
                fact.Comparison == nullptr && inverted != nullptr
                && inverted->getOpcode() == llvm::Instruction::Xor)
            {
                if (auto* one = llvm::dyn_cast<llvm::ConstantInt>(inverted->getOperand(1));
                    one != nullptr && one->isOne())
                {
                    fact.Comparison = llvm::dyn_cast<llvm::ICmpInst>(inverted->getOperand(0));
                    fact.ComparisonTruth = !fact.Truth;
                }
            }
            for (const BranchFact& previous : branchFacts)
            {
                if (fact.Condition == previous.Condition && fact.Truth != previous.Truth)
                    return false;
                if (!equivalentCompareOperands(fact.Comparison, previous.Comparison)) continue;
                auto currentPredicate = fact.Comparison->getPredicate();
                auto previousPredicate = previous.Comparison->getPredicate();
                if (currentPredicate == previousPredicate
                    && fact.ComparisonTruth != previous.ComparisonTruth)
                    return false;
                if (currentPredicate == llvm::CmpInst::getInversePredicate(previousPredicate)
                    && fact.ComparisonTruth == previous.ComparisonTruth)
                    return false;
            }
            branchFacts.push_back(fact);
            return true;
        };
        /*
         * Walking above a block re-enters an EARLIER execution of what it defines (a loop back edge):
         * a fact on a condition defined there no longer holds, unless it compares stable values
         * (constants or loads of a slot stored once). Returns the facts to restore.
         */
        auto stableOperand = [&](const llvm::Value* value) {
            if (llvm::isa<llvm::Constant>(value)) return true;
            const auto* operandLoad = llvm::dyn_cast<llvm::LoadInst>(value);
            const llvm::Value* operandSlot = operandLoad != nullptr
                ? operandLoad->getPointerOperand()->stripPointerCasts() : nullptr;
            return operandSlot != nullptr && llvm::isa<llvm::AllocaInst>(operandSlot)
                && storesToSlot(operandSlot) == 1;
        };
        auto definedIn = [](const llvm::Value* value, const llvm::BasicBlock* block) {
            const auto* instruction = llvm::dyn_cast_or_null<llvm::Instruction>(value);
            return instruction != nullptr && instruction->getParent() == block;
        };
        auto leaveBlock = [&](const llvm::BasicBlock* block) {
            std::vector<BranchFact> saved = branchFacts;
            std::erase_if(branchFacts, [&](const BranchFact& fact) {
                if (!definedIn(fact.Condition, block) && !definedIn(fact.Comparison, block)) return false;
                return fact.Comparison == nullptr || !stableOperand(fact.Comparison->getOperand(0))
                    || !stableOperand(fact.Comparison->getOperand(1));
            });
            return saved;
        };
        // T522: a store's own block must be reachable from entry under the facts gathered below
        // it (`if (k == 99) i = &loc; if (k == 99) i = &g;`). Simple paths suffice: a cycle only
        // adds facts. Exhaustion answers reachable (conservative).
        std::function<bool(llvm::BasicBlock*, std::unordered_set<const llvm::BasicBlock*>&)> reachable =
            [&](llvm::BasicBlock* block, std::unordered_set<const llvm::BasicBlock*>& onPath) {
                if (exhausted) return true;
                if (++visitedNodes > kNodeBudget)
                {
                    exhausted = true;
                    return true;
                }
                if (block == &block->getParent()->getEntryBlock()) return true;
                if (!onPath.insert(block).second) return false;
                bool any = false;
                std::vector<BranchFact> outerFacts = leaveBlock(block);
                for (llvm::BasicBlock* predecessor : llvm::predecessors(block))
                {
                    auto* branch = llvm::dyn_cast<llvm::BranchInst>(predecessor->getTerminator());
                    size_t factCount = branchFacts.size();
                    if (addBranchFact(branch, block) && reachable(predecessor, onPath)) any = true;
                    branchFacts.resize(factCount);
                    if (any || exhausted) break;
                }
                branchFacts = std::move(outerFacts);
                onPath.erase(block);
                return any || exhausted;
            };
        std::function<void(llvm::BasicBlock*, llvm::Instruction*)> walk =
            [&](llvm::BasicBlock* block, llvm::Instruction* before) {
                if (exhausted || block == nullptr) return;
                if (++visitedNodes > kNodeBudget)
                {
                    exhausted = true;
                    return;
                }
                if (!path.insert(block).second) return;
                auto current = before != nullptr ? before->getIterator() : block->end();
                while (current != block->begin())
                {
                    --current;
                    auto* store = llvm::dyn_cast<llvm::StoreInst>(&*current);
                    if (store == nullptr
                        || store->getPointerOperand()->stripPointerCasts() != slot)
                        continue;
                    std::unordered_set<const llvm::BasicBlock*> onPath;
                    if (reachable(block, onPath) && seenStores.insert(store).second)
                        stores.push_back(store);
                    path.erase(block);
                    return;
                }
                std::vector<BranchFact> outerFacts = leaveBlock(block);
                for (llvm::BasicBlock* predecessor : llvm::predecessors(block))
                {
                    auto* branch = llvm::dyn_cast<llvm::BranchInst>(predecessor->getTerminator());
                    size_t factCount = branchFacts.size();
                    if (addBranchFact(branch, block)) walk(predecessor, nullptr);
                    branchFacts.resize(factCount);
                }
                branchFacts = std::move(outerFacts);
                path.erase(block);
            };
        walk(load->getParent(), load);
        return !exhausted;
}

static std::vector<llvm::StoreInst*> StoresReachingLoad(llvm::LoadInst* load,
                                                        llvm::AllocaInst* slot,
                                                        bool refineCorrelations = false)
{
        std::vector<llvm::StoreInst*> stores = StoresReachingLoadLinear(load, slot);
        if (!refineCorrelations) return stores;
        std::vector<llvm::StoreInst*> refined;
        if (RefineStoresByCorrelatedBranches(load, slot, refined)) return refined;
        // Exhaustion keeps the linear candidates, preserving the conservative answer.
        return stores;
}

namespace
{
/*
 * Which loads of an interface slot can still see a frame box; asked for returns lexically inside a loop.
 * One forward walk per slot from the function entry over (block, holds-frame) states. It carries the
 * values of local scalars that feed branches, and skips an edge only while its condition is constant
 * on every path walked into it: the first trip of a loop is exact, later trips widen to a fixpoint.
 * A loop exit on a path that has not gone around any loop keeps the frame box: a zero-trip or 'break'
 * exit before the first store is a frame path. Once a path has gone around a loop the walk cannot count
 * trips, so the exit counts as the loop's write (as before) - the accepted, unproven case.
 */
class InterfaceFrameWalk
{
public:
    enum class StoreEffect { Keep, Frame, NonFrame };

    // The branch inputs the walk tracks, shared by every slot of one function.
    class GuardValues
    {
    public:
        explicit GuardValues(llvm::Function& F)
        {
            std::vector<const llvm::Value*> work;
            for (const llvm::BasicBlock& block : F)
            {
                const llvm::Instruction* term = block.getTerminator();
                if (const auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(term);
                    branch != nullptr && branch->isConditional())
                    work.push_back(branch->getCondition());
                else if (const auto* sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term))
                    work.push_back(sw->getCondition());
            }
            std::unordered_set<const llvm::Value*> seen;
            while (!work.empty())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(work.back());
                work.pop_back();
                if (inst == nullptr || !seen.insert(inst).second) continue;
                if (llvm::isa<llvm::PHINode>(inst) || inst->isUsedOutsideOfBlock(inst->getParent()))
                    carried_.insert(inst);
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                    if (slot != nullptr && seen.insert(slot).second && OnlyLoadedAndStored(*slot))
                    {
                        slots_.insert(slot);
                        for (const llvm::User* user : slot->users())
                            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                                work.push_back(store->getValueOperand());
                    }
                    continue;
                }
                for (const llvm::Value* operand : inst->operands())
                    work.push_back(operand);
            }
        }
        bool IsSlot(const llvm::Value* value) const { return slots_.count(value) != 0; }
        bool IsCarried(const llvm::Value* value) const { return carried_.count(value) != 0; }

    private:
        // Its address never leaves the function, so only the stores to it change it.
        static bool OnlyLoadedAndStored(const llvm::AllocaInst& slot)
        {
            llvm::Type* type = slot.getAllocatedType();
            if (!(type->isIntegerTy() || type->isPointerTy() || type->isFloatingPointTy())
                || slot.isArrayAllocation())
                return false;
            for (const llvm::User* user : slot.users())
            {
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
                    load && !load->isVolatile() && load->getType() == type)
                    continue;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (store == nullptr || store->isVolatile() || store->getValueOperand() == &slot
                    || store->getValueOperand()->getType() != type)
                    return false;
            }
            return true;
        }
        std::unordered_set<const llvm::Value*> slots_;
        std::unordered_set<const llvm::Value*> carried_;
    };

    // The value a load of this global always reads, or null when it can change.
    using GlobalReader = std::function<llvm::Constant*(llvm::GlobalVariable*)>;

    InterfaceFrameWalk(llvm::Function& F, const llvm::AllocaInst& slot, const GuardValues& guards,
                       const std::function<StoreEffect(const llvm::StoreInst&)>& storeEffect,
                       GlobalReader readGlobal)
        : function_(F), slot_(slot), guards_(guards), readGlobal_(std::move(readGlobal))
    {
        std::vector<const llvm::Value*> addresses{ &slot };
        for (size_t i = 0; i < addresses.size(); ++i)
            for (const llvm::User* user : addresses[i]->users())
            {
                if (llvm::isa<llvm::LoadInst>(user)) continue;
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                {
                    if (store->getValueOperand() == addresses[i]) { addressEscapes_ = true; return; }
                    effects_[store] = store->getPointerOperand()->stripPointerCasts() == &slot
                        ? storeEffect(*store) : StoreEffect::NonFrame;
                    continue;
                }
                // A '?:' lvalue merges the slot's address in a phi: the merged address is followed like a derived one.
                if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user)
                    || llvm::isa<llvm::PHINode>(user))
                {
                    addresses.push_back(user);
                    continue;
                }
                const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                if (call == nullptr) { addressEscapes_ = true; return; }
                if (call->isLifetimeStartOrEnd() || llvm::isa<llvm::DbgInfoIntrinsic>(call)) continue;
                const auto* copy = llvm::dyn_cast<llvm::MemTransferInst>(call);
                if (copy != nullptr && copy->getRawDest() != addresses[i]) continue;
                effects_[call] = StoreEffect::NonFrame;  // a callee handed the address may write it
            }
    }

    // The loads of the slot that some walked path reaches while it holds a frame box. None when the
    // slot's address is kept somewhere: a write through it cannot be seen here.
    std::unordered_set<const llvm::LoadInst*> Run(const llvm::LoopInfo& loopInfo) const
    {
        std::unordered_set<const llvm::LoadInst*> reached;
        if (addressEscapes_) return reached;
        // The exits of every loop that writes a non-frame box: leaving one after going around it is a write.
        std::unordered_set<const llvm::BasicBlock*> writerExits, writerHeaders;
        for (const llvm::Loop* loop : loopInfo.getLoopsInPreorder())
            if (LoopWritesNonFrame(*loop))
            {
                llvm::SmallVector<llvm::BasicBlock*, 4> exits;
                loop->getExitBlocks(exits);
                writerExits.insert(exits.begin(), exits.end());
                writerHeaders.insert(loop->getHeader());
            }

        // Reverse post-order, so a state is usually complete before its block is walked.
        std::unordered_map<const llvm::BasicBlock*, unsigned> order;
        for (const llvm::BasicBlock* block : llvm::ReversePostOrderTraversal<llvm::Function*>(&function_))
            order.emplace(block, static_cast<unsigned>(order.size()));
        std::map<Key, Env> states{ { Key{ &function_.getEntryBlock(), false, false }, Env() } };
        std::map<std::tuple<unsigned, bool, bool>, Key> work{
            { { 0u, false, false }, Key{ &function_.getEntryBlock(), false, false } } };
        while (!work.empty())
        {
            const Key key = work.begin()->second;
            work.erase(work.begin());
            const llvm::BasicBlock* block = key.Block;
            bool frame = key.Frame;
            Env env = states[key];
            Env local;
            std::unordered_map<const llvm::Value*, const llvm::Value*> storedHere;  // slot -> last value
            for (const llvm::Instruction& inst : *block)
            {
                if (auto effect = effects_.find(&inst); effect != effects_.end())
                {
                    if (effect->second != StoreEffect::Keep) frame = effect->second == StoreEffect::Frame;
                    continue;
                }
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
                {
                    if (!guards_.IsSlot(store->getPointerOperand())) continue;
                    Set(env, store->getPointerOperand(), Eval(store->getValueOperand(), local, env));
                    storedHere[store->getPointerOperand()] = store->getValueOperand();
                    continue;
                }
                if (llvm::isa<llvm::PHINode>(inst)) continue;  // set on the incoming edge
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst))
                {
                    if (frame && load->getPointerOperand()->stripPointerCasts() == &slot_) reached.insert(load);
                    if (guards_.IsSlot(load->getPointerOperand()))
                        local[load] = env.lookup(load->getPointerOperand());
                    else
                        local[load] = ReadGlobal(*load);
                }
                else
                    local[&inst] = Fold(inst, local, env);
                if (guards_.IsCarried(&inst)) Set(env, &inst, local.lookup(&inst));
            }

            const llvm::Instruction* term = block->getTerminator();
            if (term == nullptr) continue;
            const llvm::Value* condition = nullptr;
            const llvm::BasicBlock* only = nullptr;
            if (const auto* branch = llvm::dyn_cast<llvm::BranchInst>(term); branch && branch->isConditional())
            {
                condition = branch->getCondition();
                if (const auto* value = AsInt(Eval(condition, local, env)))
                    only = branch->getSuccessor(value->isZero() ? 1 : 0);
            }
            else if (const auto* sw = llvm::dyn_cast<llvm::SwitchInst>(term))
            {
                if (const auto* value = AsInt(Eval(sw->getCondition(), local, env)))
                    only = sw->findCaseValue(value)->getCaseSuccessor();
            }
            for (unsigned index = 0; index < term->getNumSuccessors(); ++index)
            {
                const llvm::BasicBlock* next = term->getSuccessor(index);
                if (only != nullptr && next != only) continue;
                Env out = env;
                // '&&' / '||' store the first operand and then branch on it: the edge tells its value.
                if (llvm::isa_and_nonnull<llvm::Instruction>(condition))
                {
                    llvm::Constant* taken = llvm::ConstantInt::getBool(condition->getContext(), index == 0);
                    if (guards_.IsCarried(condition)) out[condition] = taken;
                    for (const auto& [target, value] : storedHere)
                        if (value == condition) out[target] = taken;
                }
                for (const llvm::PHINode& phi : next->phis())
                    if (guards_.IsCarried(&phi))
                        Set(out, &phi, Eval(phi.getIncomingValueForBlock(block), local, env));
                // Only a trip around a writer loop counts: a return or exit from some other loop is no write.
                const bool around = key.Looped
                    || (order.at(next) <= order.at(block) && writerHeaders.count(next) != 0);  // a back edge
                const Key target{ next, frame && !(key.Looped && writerExits.count(next)), around };
                if (Merge(states, target, out))
                    work.insert({ { order.at(next), target.Frame, target.Looped }, target });
            }
        }
        return reached;
    }

private:
    struct Key
    {
        const llvm::BasicBlock* Block;
        bool Frame;   // the slot holds a frame box on this path
        bool Looped;  // the path has gone around a loop
        auto operator<=>(const Key&) const = default;
    };
    // Known values only: an absent entry is an unknown value.
    using Env = llvm::SmallDenseMap<const llvm::Value*, llvm::Constant*, 8>;

    static llvm::ConstantInt* AsInt(llvm::Constant* value)
    {
        return llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
    }

    // What the walk can compare: a number, the null pointer, or "some non-null address", spelled as
    // the walked function itself. A call result is never known to be either.
    llvm::Constant* Known(const llvm::Value* value) const
    {
        if (const auto* global = llvm::dyn_cast<llvm::GlobalValue>(value))
            return global->hasExternalWeakLinkage() ? nullptr : &function_;
        if (llvm::isa<llvm::AllocaInst>(value)) return &function_;
        if (llvm::isa<llvm::ConstantInt>(value) || llvm::isa<llvm::ConstantFP>(value)
            || llvm::isa<llvm::ConstantPointerNull>(value))
            return const_cast<llvm::Constant*>(llvm::cast<llvm::Constant>(value));
        return nullptr;
    }

    llvm::Constant* ReadGlobal(const llvm::LoadInst& load) const
    {
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(
            const_cast<llvm::Value*>(load.getPointerOperand()->stripPointerCasts()));
        if (global == nullptr || load.isVolatile()) return nullptr;
        llvm::Constant* value = readGlobal_(global);
        return value != nullptr && value->getType() == load.getType() ? Known(value) : nullptr;
    }

    static void Set(Env& env, const llvm::Value* key, llvm::Constant* value)
    {
        if (value != nullptr) env[key] = value;
        else env.erase(key);
    }

    llvm::Constant* Eval(const llvm::Value* value, const Env& local, const Env& env) const
    {
        if (llvm::Constant* literal = Known(value)) return literal;
        auto here = local.find(value);
        return here != local.end() ? here->second : env.lookup(value);
    }

    llvm::Constant* Fold(const llvm::Instruction& inst, const Env& local, const Env& env) const
    {
        const llvm::DataLayout& layout = function_.getParent()->getDataLayout();
        llvm::Constant* result = nullptr;
        if (const auto* cmp = llvm::dyn_cast<llvm::CmpInst>(&inst))
        {
            llvm::Constant* left = Eval(cmp->getOperand(0), local, env);
            llvm::Constant* right = Eval(cmp->getOperand(1), local, env);
            if (left == nullptr || right == nullptr) return nullptr;
            const auto predicate = cmp->getPredicate();
            std::optional<bool> truth;
            if (AsInt(left) && AsInt(right))
                truth = llvm::ICmpInst::compare(AsInt(left)->getValue(), AsInt(right)->getValue(), predicate);
            else if (llvm::isa<llvm::ConstantFP>(left) && llvm::isa<llvm::ConstantFP>(right))
                truth = llvm::FCmpInst::compare(llvm::cast<llvm::ConstantFP>(left)->getValueAPF(),
                    llvm::cast<llvm::ConstantFP>(right)->getValueAPF(), predicate);
            else if (cmp->isEquality() && left->getType()->isPointerTy())
            {
                // Two non-null addresses may still differ; only a null side decides.
                const bool leftNull = llvm::isa<llvm::ConstantPointerNull>(left);
                const bool rightNull = llvm::isa<llvm::ConstantPointerNull>(right);
                if (leftNull || rightNull)
                    truth = (leftNull == rightNull) == (predicate == llvm::CmpInst::ICMP_EQ);
            }
            return truth ? llvm::ConstantInt::getBool(inst.getContext(), *truth) : nullptr;
        }
        if (const auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst))
        {
            llvm::Constant* left = Eval(binary->getOperand(0), local, env);
            llvm::Constant* right = Eval(binary->getOperand(1), local, env);
            if (left != nullptr && right != nullptr)
                result = llvm::ConstantFoldBinaryOpOperands(binary->getOpcode(), left, right, layout);
            else if (llvm::ConstantInt* known = AsInt(left != nullptr ? left : right);
                     known != nullptr && inst.getType()->isIntegerTy(1)
                     && ((binary->getOpcode() == llvm::Instruction::And && known->isZero())
                         || (binary->getOpcode() == llvm::Instruction::Or && !known->isZero())))
                return known;
        }
        else if (const auto* unary = llvm::dyn_cast<llvm::UnaryOperator>(&inst))
        {
            if (llvm::Constant* source = Eval(unary->getOperand(0), local, env))
                result = llvm::ConstantFoldUnaryOpOperand(unary->getOpcode(), source, layout);
        }
        else if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(&inst))
        {
            if (llvm::Constant* source = Eval(cast->getOperand(0), local, env))
                result = llvm::ConstantFoldCastOperand(cast->getOpcode(), source, inst.getType(), layout);
        }
        else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(&inst))
        {
            if (const llvm::ConstantInt* chosen = AsInt(Eval(select->getCondition(), local, env)))
                return Eval(chosen->isZero() ? select->getFalseValue() : select->getTrueValue(), local, env);
        }
        return result != nullptr ? Known(result) : nullptr;
    }

    // Keeps only the constants both sides agree on. True when the state is new or got weaker.
    static bool Merge(std::map<Key, Env>& states, const Key& key, const Env& in)
    {
        auto [state, isNew] = states.try_emplace(key, in);
        if (isNew) return true;
        llvm::SmallVector<const llvm::Value*, 8> dropped;
        for (const auto& [value, constant] : state->second)
            if (in.lookup(value) != constant) dropped.push_back(value);
        for (const llvm::Value* value : dropped)
            state->second.erase(value);
        return !dropped.empty();
    }

    // Does the loop's body write a non-frame box?
    bool LoopWritesNonFrame(const llvm::Loop& loop) const
    {
        for (const llvm::BasicBlock* block : loop.blocks())
            for (const llvm::Instruction& inst : *block)
                if (auto effect = effects_.find(&inst);
                    effect != effects_.end() && effect->second == StoreEffect::NonFrame)
                    return true;
        return false;
    }

    llvm::Function& function_;
    const llvm::AllocaInst& slot_;
    const GuardValues& guards_;
    GlobalReader readGlobal_;
    std::unordered_map<const llvm::Instruction*, StoreEffect> effects_;
    bool addressEscapes_ = false;
};
}

void LLVMBackend::RunInterfaceReturnDangleCheck(llvm::Function* F)
{
        if (!F) return;
        auto it = pendingReturnDangleChecks_.find(F);
        if (it == pendingReturnDangleChecks_.end()) return;
        std::vector<PendingReturnDangleCheck> pending = std::move(it->second);
        pendingReturnDangleChecks_.erase(it);
        // Reaching-slot rechecks first: a box they mark FrameStorage feeds the fat-slot checks below.
        std::set<std::pair<int, int>> recheckLogged;
        for (const auto& rec : pending)
        {
            if (rec.OwnerStillHolds && rec.OwnerStillHolds() && recheckLogged.insert({ rec.Line, rec.Col }).second)
            {
                SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
                LogError(rec.AliasMessage);
            }
            if (rec.ReturnedLoad != nullptr || rec.Slot == nullptr || rec.Block == nullptr) continue;
            std::vector<llvm::Value*> reaching;
            if (!MainListener::ReachingPointerSlotStores(rec.Slot, rec.Block, rec.Before, reaching)) continue;
            int kind = 0;
            for (llvm::Value* value : reaching)
                if (std::find(rec.Seen.begin(), rec.Seen.end(), value) == rec.Seen.end())
                    kind = std::max(kind, ReachingSlotValueDangleKind(value, this, F));
            if (kind == 0 || (rec.RawPointerReturn && kind != 2)) continue;
            if (rec.BoxFatValue != nullptr)
            {
                for (auto& box : interfaceBoxRecords_)
                    if (box.FatValue == rec.BoxFatValue)
                    {
                        if (kind == 2) box.Source = InterfaceBoxSource::FrameStorage;
                        else box.AliasOfOwnedLocal = true;
                    }
                continue;
            }
            if (!recheckLogged.insert({ rec.Line, rec.Col }).second) continue;
            SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
            LogError(kind == 2 ? rec.FrameMessage : rec.AliasMessage);
        }
        llvm::DominatorTree dominatorTree(*F);
        llvm::LoopInfo loopInfo(dominatorTree);
        llvm::PostDominatorTree postDominatorTree(*F);
        std::optional<InterfaceFrameWalk::GuardValues> guardValues;
        std::map<const llvm::AllocaInst*, std::unordered_set<const llvm::LoadInst*>> frameWalks;

        for (const auto& rec : pending)
        {
            if (!rec.Slot || !rec.ReturnedLoad) continue;
            bool aliasOfOwnedLocal = false;
            bool frameBorrowViaCall = false;
            bool unprovenViaCall = false;  // T522: the frame verdict came from unproven provenance
            bool sawNullReachingStore = false;
            std::string frameStorageClassName;
            std::unordered_set<const llvm::Value*> valuePath;
            std::unordered_map<const llvm::LoadInst*, std::vector<llvm::StoreInst*>> storeMemo;
            std::unordered_set<const llvm::LoadInst*> activeLoads;
            std::function<std::vector<llvm::StoreInst*>(llvm::LoadInst*, llvm::AllocaInst*)>
                storesForLoad;
            std::function<void(const llvm::Value*, int)> inspectValue =
                [&](const llvm::Value* value, int depth) {
                    if (value == nullptr || depth > 16 || !valuePath.insert(value).second) return;
                    if (llvm::isa<llvm::UndefValue>(value)
                        || llvm::isa<llvm::ConstantAggregateZero>(value)
                        || (llvm::isa<llvm::Constant>(value)
                            && llvm::cast<llvm::Constant>(value)->isNullValue()))
                    {
                        valuePath.erase(value);
                        return;
                    }
                    if (const InterfaceBoxRecord* box = FindInterfaceBoxByFatValue(value))
                    {
                        aliasOfOwnedLocal = aliasOfOwnedLocal || box->AliasOfOwnedLocal;
                        if (frameStorageClassName.empty()
                            && box->Source == InterfaceBoxSource::FrameStorage)
                            frameStorageClassName = box->SourceClassName;
                        valuePath.erase(value);
                        return;
                    }
                    if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                    {
                        for (const llvm::Value* incoming : phi->incoming_values())
                            inspectValue(incoming, depth + 1);
                        valuePath.erase(value);
                        return;
                    }
                    if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                    {
                        inspectValue(select->getTrueValue(), depth + 1);
                        inspectValue(select->getFalseValue(), depth + 1);
                        valuePath.erase(value);
                        return;
                    }
                    // T522: an interface produced by a non-'move' call borrows its pointer arguments.
                    if (llvm::isa<llvm::CallBase>(value) && value->getType() == GetFatPtrType())
                    {
                        auto cached = fatCallBorrowKinds_.find(value);
                        const int borrow = cached != fatCallBorrowKinds_.end() ? cached->second
                            : CallResultFrameBorrowKind(const_cast<llvm::Value*>(value), this, F);
                        aliasOfOwnedLocal = aliasOfOwnedLocal || borrow == 1;
                        frameBorrowViaCall = frameBorrowViaCall || borrow == 2 || borrow == 3;
                        unprovenViaCall = unprovenViaCall || borrow == 3;
                        valuePath.erase(value);
                        return;
                    }
                    if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                        load != nullptr && load->getType() == GetFatPtrType())
                    {
                        auto* sourceSlot = llvm::dyn_cast<llvm::AllocaInst>(
                            load->getPointerOperand()->stripPointerCasts());
                        if (sourceSlot != nullptr)
                        {
                            std::vector<llvm::StoreInst*> sourceStores = storesForLoad(
                                const_cast<llvm::LoadInst*>(load),
                                const_cast<llvm::AllocaInst*>(sourceSlot));
                            for (const llvm::StoreInst* store : sourceStores)
                                inspectValue(store->getValueOperand(), depth + 1);
                        }
                    }
                    valuePath.erase(value);
                };
            storesForLoad = [&](llvm::LoadInst* load, llvm::AllocaInst* slot) {
                if (load == nullptr || slot == nullptr) return std::vector<llvm::StoreInst*>{};
                auto cached = storeMemo.find(load);
                if (cached != storeMemo.end()) return cached->second;
                std::vector<llvm::StoreInst*> linear = StoresReachingLoad(load, slot);
                if (!activeLoads.insert(load).second) return linear;

                bool savedAlias = aliasOfOwnedLocal;
                bool savedFrameCall = frameBorrowViaCall;
                bool savedUnproven = unprovenViaCall;
                std::string savedFrame = frameStorageClassName;
                aliasOfOwnedLocal = false;
                frameBorrowViaCall = false;
                frameStorageClassName.clear();
                valuePath.clear();
                for (const llvm::StoreInst* store : linear)
                    inspectValue(store->getValueOperand(), 0);
                bool hasDangerousStore = aliasOfOwnedLocal || frameBorrowViaCall
                    || !frameStorageClassName.empty();
                aliasOfOwnedLocal = savedAlias;
                frameBorrowViaCall = savedFrameCall;
                unprovenViaCall = savedUnproven;
                frameStorageClassName = std::move(savedFrame);
                valuePath.clear();

                if (hasDangerousStore)
                    linear = StoresReachingLoad(load, slot, true);
                activeLoads.erase(load);
                storeMemo.emplace(load, linear);
                return linear;
            };

            std::vector<llvm::StoreInst*> reachingStores = storesForLoad(rec.ReturnedLoad, rec.Slot);
            for (const llvm::StoreInst* store : reachingStores)
            {
                const llvm::Value* value = store->getValueOperand();
                sawNullReachingStore = sawNullReachingStore
                    || llvm::isa<llvm::UndefValue>(value)
                    || llvm::isa<llvm::ConstantAggregateZero>(value)
                    || (llvm::isa<llvm::Constant>(value)
                        && llvm::cast<llvm::Constant>(value)->isNullValue());
                inspectValue(store->getValueOperand(), 0);
            }

            // Existing interface-return behavior treats a reachable null box as neutral evidence.
            if (sawNullReachingStore) frameStorageClassName.clear();

            // Loops are not unrolled; keep accepting when one can write a non-frame box.
            if (!frameStorageClassName.empty())
            {
                // A loop writer copied from another interface local (`r = t;`) writes what reaches that copy.
                std::function<bool(const llvm::Value*, int)> mayWriteNonFrame =
                    [&](const llvm::Value* value, int depth) {
                        if (llvm::isa<llvm::UndefValue>(value) || llvm::isa<llvm::ConstantAggregateZero>(value)
                            || (llvm::isa<llvm::Constant>(value) && llvm::cast<llvm::Constant>(value)->isNullValue()))
                            return true;
                        if (const InterfaceBoxRecord* box = FindInterfaceBoxByFatValue(value))
                            return box->Source != InterfaceBoxSource::FrameStorage;
                        const auto* copy = llvm::dyn_cast<llvm::LoadInst>(value);
                        auto* from = copy != nullptr && copy->getType() == GetFatPtrType()
                            ? llvm::dyn_cast<llvm::AllocaInst>(copy->getPointerOperand()->stripPointerCasts()) : nullptr;
                        if (from == nullptr || from == rec.Slot || depth > 8) return true;
                        std::vector<llvm::StoreInst*> copied = storesForLoad(const_cast<llvm::LoadInst*>(copy),
                            const_cast<llvm::AllocaInst*>(from));
                        if (copied.empty()) return true;
                        for (const llvm::StoreInst* source : copied)
                            if (mayWriteNonFrame(source->getValueOperand(), depth + 1)) return true;
                        return false;
                    };
                std::vector<const llvm::StoreInst*> frameLoopWriters;
                std::vector<const llvm::StoreInst*> nonFrameLoopWriters;
                std::function<bool(const llvm::Value*, int)> mayWriteFrame =
                    [&](const llvm::Value* value, int depth) {
                        if (llvm::isa<llvm::UndefValue>(value) || llvm::isa<llvm::ConstantAggregateZero>(value)
                            || (llvm::isa<llvm::Constant>(value) && llvm::cast<llvm::Constant>(value)->isNullValue()))
                            return false;
                        if (const InterfaceBoxRecord* box = FindInterfaceBoxByFatValue(value))
                            return box->Source == InterfaceBoxSource::FrameStorage;
                        const auto* copy = llvm::dyn_cast<llvm::LoadInst>(value);
                        auto* from = copy != nullptr && copy->getType() == GetFatPtrType()
                            ? llvm::dyn_cast<llvm::AllocaInst>(copy->getPointerOperand()->stripPointerCasts()) : nullptr;
                        if (from != nullptr && from != rec.Slot && depth <= 8)
                        {
                            std::vector<llvm::StoreInst*> copied = storesForLoad(const_cast<llvm::LoadInst*>(copy),
                                const_cast<llvm::AllocaInst*>(from));
                            for (const llvm::StoreInst* source : copied)
                                if (mayWriteFrame(source->getValueOperand(), depth + 1)) return true;
                            if (!copied.empty()) return false;
                        }
                        return false;
                    };
                for (const llvm::User* user : rec.Slot->users())
                {
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (store == nullptr
                        || store->getPointerOperand()->stripPointerCasts() != rec.Slot
                        || loopInfo.getLoopFor(store->getParent()) == nullptr)
                        continue;
                    if (mayWriteNonFrame(store->getValueOperand(), 0))
                        nonFrameLoopWriters.push_back(store);
                    if (mayWriteFrame(store->getValueOperand(), 0))
                        frameLoopWriters.push_back(store);
                }
                // True when both stores sit in one loop nest (their innermost loops are nested or equal).
                auto sharesIteration = [&](const llvm::StoreInst* later, const llvm::StoreInst* earlier) {
                    const llvm::Loop* earlierLoop = loopInfo.getLoopFor(earlier->getParent());
                    const llvm::Loop* laterLoop = loopInfo.getLoopFor(later->getParent());
                    for (const llvm::Loop* a = earlierLoop; a != nullptr; a = a->getParentLoop())
                        for (const llvm::Loop* b = laterLoop; b != nullptr; b = b->getParentLoop())
                            if (a == b) return true;
                    return false;
                };
                auto postDominatesInIteration = [&](const llvm::StoreInst* later, const llvm::StoreInst* earlier) {
                    if (!sharesIteration(later, earlier)) return false;
                    if (later->getParent() == earlier->getParent()) return earlier->comesBefore(later);
                    if (postDominatorTree.getNode(later->getParent()) == nullptr
                        || postDominatorTree.getNode(earlier->getParent()) == nullptr)
                        return false;
                    return postDominatorTree.dominates(later->getParent(), earlier->getParent());
                };
                struct GuardFact
                {
                    const llvm::BranchInst* Branch;
                    const llvm::Value* Condition;
                    bool Truth;
                    const llvm::ICmpInst* Comparison;
                    bool ComparisonTruth;
                    const llvm::BasicBlock* Taken;  // the successor that dominates the guarded store
                };
                // Guards come from the store's own loop only; memoized per store (compile-time cliff).
                std::unordered_map<const llvm::StoreInst*, std::vector<GuardFact>> guardMemo;
                auto guardFacts = [&](const llvm::StoreInst* store) -> const std::vector<GuardFact>& {
                    auto cached = guardMemo.find(store);
                    if (cached != guardMemo.end()) return cached->second;
                    std::vector<GuardFact> facts;
                    const llvm::Loop* own = loopInfo.getLoopFor(store->getParent());
                    if (own != nullptr && dominatorTree.getNode(store->getParent()) != nullptr)
                        for (const llvm::BasicBlock* block : own->blocks())
                        {
                            const auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(block->getTerminator());
                            if (branch == nullptr || !branch->isConditional()
                                || branch->getSuccessor(0) == branch->getSuccessor(1))
                                continue;
                            if (dominatorTree.getNode(branch->getSuccessor(0)) == nullptr
                                || dominatorTree.getNode(branch->getSuccessor(1)) == nullptr)
                                continue;
                            const bool trueDominates = dominatorTree.dominates(
                                branch->getSuccessor(0), store->getParent());
                            const bool falseDominates = dominatorTree.dominates(
                                branch->getSuccessor(1), store->getParent());
                            if (trueDominates == falseDominates) continue;
                            GuardFact fact{ branch, branch->getCondition(), trueDominates,
                                llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition()), trueDominates,
                                trueDominates ? branch->getSuccessor(0) : branch->getSuccessor(1) };
                            if (fact.Comparison == nullptr)
                                if (const auto* inverted = llvm::dyn_cast<llvm::BinaryOperator>(fact.Condition);
                                    inverted != nullptr && inverted->getOpcode() == llvm::Instruction::Xor)
                                    if (const auto* one = llvm::dyn_cast<llvm::ConstantInt>(inverted->getOperand(1));
                                        one != nullptr && one->isOne())
                                    {
                                        fact.Comparison = llvm::dyn_cast<llvm::ICmpInst>(inverted->getOperand(0));
                                        fact.ComparisonTruth = !fact.Truth;
                                    }
                            facts.push_back(fact);
                        }
                    return guardMemo.emplace(store, std::move(facts)).first->second;
                };
                // Every store to each slot, built once, so stability checks do not rescan the function.
                std::unordered_map<const llvm::Value*, std::vector<const llvm::StoreInst*>> storesBySlot;
                for (const llvm::BasicBlock& block : *F)
                    for (const llvm::Instruction& instruction : block)
                        if (const auto* slotStore = llvm::dyn_cast<llvm::StoreInst>(&instruction))
                            storesBySlot[slotStore->getPointerOperand()->stripPointerCasts()].push_back(slotStore);
                auto sameConditionOperand = [&](const llvm::Value* left, const llvm::Value* right) {
                    if (left == right) return true;
                    const auto* leftLoad = llvm::dyn_cast<llvm::LoadInst>(left);
                    const auto* rightLoad = llvm::dyn_cast<llvm::LoadInst>(right);
                    if (leftLoad == nullptr || rightLoad == nullptr) return false;
                    const llvm::Value* leftSlot = leftLoad->getPointerOperand()->stripPointerCasts();
                    const llvm::Value* rightSlot = rightLoad->getPointerOperand()->stripPointerCasts();
                    if (leftSlot != rightSlot || !llvm::isa<llvm::AllocaInst>(leftSlot)) return false;
                    return true;
                };
                auto sameComparisonOperands = [&](const llvm::ICmpInst* left, const llvm::ICmpInst* right) {
                    return left != nullptr && right != nullptr
                        && ((sameConditionOperand(left->getOperand(0), right->getOperand(0))
                                && sameConditionOperand(left->getOperand(1), right->getOperand(1)))
                            || (sameConditionOperand(left->getOperand(0), right->getOperand(1))
                                && sameConditionOperand(left->getOperand(1), right->getOperand(0))));
                };
                auto conditionStableBetween = [&](const GuardFact& earlier, const GuardFact& later) {
                    if (earlier.Condition == later.Condition) return true;
                    if (earlier.Comparison == nullptr || later.Comparison == nullptr) return false;
                    std::vector<const llvm::Value*> watchedSlots;
                    for (const llvm::Value* left : earlier.Comparison->operands())
                        for (const llvm::Value* right : later.Comparison->operands())
                            if (sameConditionOperand(left, right))
                                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(left))
                                    watchedSlots.push_back(load->getPointerOperand()->stripPointerCasts());
                    std::sort(watchedSlots.begin(), watchedSlots.end());
                    watchedSlots.erase(std::unique(watchedSlots.begin(), watchedSlots.end()), watchedSlots.end());
                    for (const llvm::Value* slot : watchedSlots)
                    {
                        auto found = storesBySlot.find(slot);
                        if (found == storesBySlot.end()) continue;
                        for (const llvm::StoreInst* slotStore : found->second)
                        {
                            const llvm::BasicBlock* storeBlock = slotStore->getParent();
                            // comesBefore is defined only within one block; across blocks the order is unknown.
                            if (storeBlock == earlier.Branch->getParent())
                            {
                                if (earlier.Comparison->getParent() != storeBlock
                                    || earlier.Comparison->comesBefore(slotStore)) return false;
                                continue;
                            }
                            if (storeBlock == later.Branch->getParent())
                            {
                                if (later.Comparison->getParent() != storeBlock
                                    || slotStore->comesBefore(later.Comparison)) return false;
                                continue;
                            }
                            if (dominatorTree.dominates(storeBlock, earlier.Branch->getParent())) continue;
                            const llvm::Loop* loop = loopInfo.getLoopFor(later.Branch->getParent());
                            bool loopLatch = false;
                            for (const llvm::Loop* current = loop; current != nullptr;
                                 current = current->getParentLoop())
                                loopLatch = loopLatch || current->getLoopLatch() == storeBlock;
                            if (loopLatch) continue;
                            return false;
                        }
                    }
                    return true;
                };
                auto sameGuardOutcome = [&](const GuardFact& left, const GuardFact& right) {
                    if (left.Condition == right.Condition) return left.Truth == right.Truth;
                    if (!sameComparisonOperands(left.Comparison, right.Comparison)
                        || !conditionStableBetween(left, right)) return false;
                    const auto leftPredicate = left.Comparison->getPredicate();
                    const auto rightPredicate = right.Comparison->getPredicate();
                    if (leftPredicate == rightPredicate)
                        return left.ComparisonTruth == right.ComparisonTruth;
                    if (leftPredicate == llvm::CmpInst::getInversePredicate(rightPredicate))
                        return left.ComparisonTruth != right.ComparisonTruth;
                    return false;
                };
                // The kill must run whenever the later guard takes its edge: its block post-dominates that edge.
                auto killRunsOnGuardEdge = [&](const llvm::StoreInst* store, const GuardFact& fact) {
                    return postDominatorTree.getNode(store->getParent()) != nullptr
                        && postDominatorTree.getNode(fact.Taken) != nullptr
                        && postDominatorTree.dominates(store->getParent(), fact.Taken);
                };
                auto killedByCorrelatedGuard = [&](const llvm::StoreInst* later, const llvm::StoreInst* earlier) {
                    if (!sharesIteration(later, earlier)
                        || postDominatorTree.getNode(earlier->getParent()) == nullptr) return false;
                    const auto& frameFacts = guardFacts(earlier);
                    const auto& laterFacts = guardFacts(later);
                    for (const GuardFact& frameFact : frameFacts)
                        for (const GuardFact& laterFact : laterFacts)
                            if (frameFact.Branch != laterFact.Branch
                                && dominatorTree.getNode(frameFact.Branch->getParent()) != nullptr
                                && dominatorTree.getNode(laterFact.Branch->getParent()) != nullptr
                                && postDominatorTree.getNode(laterFact.Branch->getParent()) != nullptr
                                && dominatorTree.dominates(frameFact.Branch->getParent(),
                                    laterFact.Branch->getParent())
                                && postDominatorTree.dominates(laterFact.Branch->getParent(),
                                    earlier->getParent())
                                && killRunsOnGuardEdge(later, laterFact)
                                && sameGuardOutcome(frameFact, laterFact))
                                return true;
                    return false;
                };
                bool everyFrameWriterKilled = !frameLoopWriters.empty();
                for (const llvm::StoreInst* frameWriter : frameLoopWriters)
                {
                    // Plain post-dominance first (cheap); the correlated-guard path only when it fails.
                    bool killed = false;
                    for (const llvm::StoreInst* nonFrameWriter : nonFrameLoopWriters)
                        if (nonFrameWriter != frameWriter && postDominatesInIteration(nonFrameWriter, frameWriter))
                        {
                            killed = true;
                            break;
                        }
                    for (const llvm::StoreInst* nonFrameWriter : nonFrameLoopWriters)
                        if (!killed && nonFrameWriter != frameWriter
                            && killedByCorrelatedGuard(nonFrameWriter, frameWriter))
                            killed = true;
                    if (!killed)
                    {
                        everyFrameWriterKilled = false;
                        break;
                    }
                }
                // Pre-loop frame stores with a loop writer, or every in-loop frame writer killed, clear the
                // verdict unless the walk finds a path that keeps the frame box to this return (RULED 2026-12-24).
                const bool onlyPreLoopFrame = frameLoopWriters.empty() && !nonFrameLoopWriters.empty();
                auto frameReachesReturn = [&]() {
                    // One walk serves every return of this slot, in a loop or after one.
                    auto [walk, isNew] = frameWalks.try_emplace(rec.Slot);
                    if (isNew)
                    {
                        if (!guardValues) guardValues.emplace(*F);
                        // A store outside every natural loop brings a frame box; one inside a loop was
                        // already judged by the kill analysis above, so it only counts as a kill.
                        auto storeEffect = [&](const llvm::StoreInst& store) {
                            const llvm::Value* value = store.getValueOperand();
                            if (loopInfo.getLoopFor(store.getParent()) == nullptr && mayWriteFrame(value, 0))
                                return InterfaceFrameWalk::StoreEffect::Frame;
                            return mayWriteNonFrame(value, 0) ? InterfaceFrameWalk::StoreEffect::NonFrame
                                : InterfaceFrameWalk::StoreEffect::Keep;
                        };
                        // An enum member or a const global cannot change; other globals can.
                        auto readGlobal = [&](llvm::GlobalVariable* global) -> llvm::Constant* {
                            if (!global->isConstant() && !IsEnumMemberStorage(global)) return nullptr;
                            return GlobalConstantValue(global);
                        };
                        walk->second = InterfaceFrameWalk(*F, *rec.Slot, *guardValues, storeEffect, readGlobal)
                            .Run(loopInfo);
                    }
                    return walk->second.count(rec.ReturnedLoad) != 0;
                };
                if ((onlyPreLoopFrame || everyFrameWriterKilled) && !frameReachesReturn())
                    frameStorageClassName.clear();
            }

            if (aliasOfOwnedLocal)
            {
                SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
                LogError(std::format(
                    "cannot return a borrow of a local owner as interface '{}' - the owning local "
                    "is freed when this function returns and a borrow cannot outlive its owner; "
                    "return the owning local itself ('return t;' from a 'move' function) or a heap "
                    "object", rec.InterfaceName));
            }
            if (frameBorrowViaCall && frameStorageClassName.empty() && unprovenViaCall)
            {
                SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
                LogError(UnprovenInterfaceReturnText(*this, rec.InterfaceName));
            }
            else if (frameBorrowViaCall && frameStorageClassName.empty())
            {
                SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
                LogError(std::format("cannot return a local value as interface '{}' - "
                    "the interface fat pointer would dangle once this function returns; "
                    "allocate the object on the heap and return the pointer", rec.InterfaceName));
            }
            if (!frameStorageClassName.empty())
            {
                SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
                LogError(std::format(
                    "cannot return local value '{}' as interface '{}' - the interface fat "
                    "pointer would dangle once this function returns; allocate on the heap "
                    "('new {}') and return the pointer", frameStorageClassName,
                    rec.InterfaceName, frameStorageClassName));
            }
        }
    }

void LLVMBackend::EraseLentSelfCopies(llvm::Function* F)
{
        std::erase_if(lentSelfCopies_, [&](const llvm::WeakVH& handle) {
            auto* copy = llvm::dyn_cast_or_null<llvm::CallInst>(static_cast<llvm::Value*>(handle));
            if (copy == nullptr || copy->getParent() == nullptr) return true;
            if (copy->getFunction() != F) return false;
            if (copy->use_empty()) copy->eraseFromParent();
            return true;
        });
}

void LLVMBackend::RunDeferredEndOfBodyChecks(llvm::Function* F)
{
        if (F == nullptr) return;
        EraseLentSelfCopies(F);
        RunNullDerefDataflow(F);
        RunInterfaceReturnDangleCheck(F);
        RunNullIfaceDispatchCheck(F);
        RunAliasOriginCheck(F);
        TrimMoveEvents(F);
}

// The body is complete: drops the events RunMoveDataflow cannot report on. movedf::AnalyzeFunction
// reads only names with a Use, and a name never moved matters there only to place a field clobber.
void LLVMBackend::TrimMoveEvents(llvm::Function* F)
{
        auto log = moveEventLog_.find(F);
        if (log == moveEventLog_.end()) return;
        auto& events = log->second;
        constexpr int kUsed = 1, kMoved = 2;
        llvm::DenseMap<llvm::StringRef, int> names;
        for (const auto& event : events)
        {
            if (event.kind == movedf::EventKind::Use) names[event.name] |= kUsed;
            else if (event.kind == movedf::EventKind::KillWhole || event.kind == movedf::EventKind::KillField)
                names[event.name] |= kMoved;
        }
        bool anyKill = false, clobberable = false;
        for (const auto& event : events)
            if (auto it = names.find(event.name); it != names.end() && (it->second & kUsed))
            {
                anyKill |= event.kind == movedf::EventKind::KillWhole || event.kind == movedf::EventKind::KillField;
                clobberable |= event.kind == movedf::EventKind::KillField && !event.field.empty()
                    && event.clobberable && event.anchored;
            }
        if (!anyKill) { moveEventLog_.erase(log); return; }
        const int keep = clobberable ? kUsed : (kUsed | kMoved);
        std::vector<movedf::Event> kept;
        for (const auto& event : events)
            if (auto it = names.find(event.name); it != names.end() && (it->second & keep) == keep)
                kept.push_back(event);
        kept.shrink_to_fit();
        events = std::move(kept);
}

void LLVMBackend::RunAliasOriginCheck(llvm::Function* F)
{
        // Answer this body's alias-origin keys now, so the diagnostic lands inside its scope.
        ResolveAliasOriginVias(F);
        auto log = moveEventLog_.find(F);
        if (log == moveEventLog_.end()) return;
        std::unordered_set<std::string> keys;
        for (const auto& binding : aliasOriginBindings_)
            if (binding.Function == F)
            {
                // Kills are keyed per freed byte range: "<key>.@lo:hi".
                auto kill = aliasOriginKills_.lower_bound(binding.Key + ".");
                if (kill != aliasOriginKills_.end() && kill->first.starts_with(binding.Key + "."))
                    keys.insert(binding.Key);
            }
        if (keys.empty()) return;
        /*
         * A whole read of a pointer local into an alias local (`ip`, holding `&x.inner`) takes only
         * the bytes its load lets escape: a dereference (`ip->n`) notes its own read; a constant
         * field address passed on (`_get(&ip->u)`) takes that field; the pointer itself, all of it.
         */
        const llvm::DataLayout& dl = module->getDataLayout();
        std::vector<movedf::Event> events;
        for (const auto& event : log->second)
        {
            if (keys.count(event.name) == 0) continue;
            uint64_t at = 0, end = 0;
            if (event.via.get().pointerRead == nullptr || !movedf::ParseByteRangeField(event.field, at, end))
            {
                events.push_back(event);
                continue;
            }
            bool whole = false, any = false;
            int64_t lo = 0, hi = 0;
            std::function<void(const llvm::Value*, int64_t, bool, int)> scan =
                [&](const llvm::Value* pointer, int64_t offset, bool known, int depth) {
                    for (const llvm::User* user : pointer->users())
                    {
                        if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(user);
                            gep != nullptr && gep->getPointerOperand() == pointer && depth < 8)
                        {
                            llvm::APInt step(dl.getIndexTypeSizeInBits(gep->getType()), 0);
                            const bool constant = known && gep->accumulateConstantOffset(dl, step);
                            scan(gep, constant ? offset + step.getSExtValue() : 0, constant, depth + 1);
                            continue;
                        }
                        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
                            load != nullptr && load->getPointerOperand() == pointer)
                            continue;
                        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                            store != nullptr && store->getPointerOperand() == pointer && store->getValueOperand() != pointer)
                            continue;
                        if (llvm::isa<llvm::ICmpInst>(user)) continue;
                        const auto* field = llvm::dyn_cast<llvm::GEPOperator>(pointer);
                        if (!known || field == nullptr || !field->getResultElementType()->isSized())
                        {
                            whole = true;
                            continue;
                        }
                        const int64_t size = static_cast<int64_t>(dl.getTypeAllocSize(field->getResultElementType()));
                        lo = any ? std::min(lo, offset) : offset;
                        hi = any ? std::max(hi, offset + size) : offset + size;
                        any = true;
                    }
                };
            scan(event.via.get().pointerRead, 0, true, 0);
            if (whole)
            {
                events.push_back(event);
                continue;
            }
            // `ip + 1` may leave the pointee but stays inside the alias local: clamp to all of it.
            uint64_t rootSize = end;
            for (const auto& binding : aliasOriginBindings_)
                if (binding.Function == F && binding.Key == event.name) rootSize = binding.RootSize;
            const int64_t from = std::max<int64_t>(0, static_cast<int64_t>(at) + lo);
            const int64_t to = std::min<int64_t>(static_cast<int64_t>(rootSize), static_cast<int64_t>(at) + hi);
            if (!any || from >= to) continue;
            movedf::Event narrowed = event;
            narrowed.field = std::format("@{}:{}", from, to);
            events.push_back(std::move(narrowed));
        }
        // The module-end pass must not answer these keys again: no kill is left for them there.
        for (auto& event : log->second)
            if (keys.count(event.name) != 0)
            {
                event.kind = movedf::EventKind::Use;
                event.reportLinear = false;
            }
        std::vector<movedf::Divergence> diverged = movedf::AnalyzeFunction(F, events);
        const movedf::Divergence* earliest = nullptr;
        for (const auto& d : diverged)
            if (d.line > 0 && (earliest == nullptr || d.line < earliest->line
                               || (d.line == earliest->line && d.col < earliest->col)))
                earliest = &d;
        if (earliest == nullptr) return;
        const std::string message = AliasOriginDivergenceMessage(earliest->path);
        if (message.empty()) return;
        SetSourceLocation(earliest->line, earliest->col);
        LogError(message);
}

bool LLVMBackend::InterfaceSlotIsFrameLocal(const llvm::Value* slot) const
{
        llvm::SmallPtrSet<const llvm::Value*, 16> seen;
        llvm::SmallVector<const llvm::Value*, 16> work;
        seen.insert(slot);
        work.push_back(slot);
        unsigned budget = 1024;
        while (!work.empty())
        {
            if (budget-- == 0) return false;
            const llvm::Value* cur = work.pop_back_val();
            for (const llvm::User* u : cur->users())
            {
                if (llvm::isa<llvm::LoadInst>(u)) continue;
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(u))
                {
                    // The address stored elsewhere is an escape, not a write.
                    if (st->getPointerOperand() == cur) continue;
                    return false;
                }
                if (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(u))
                {
                    if (!gep->hasAllConstantIndices()) return false;
                    if (seen.insert(gep).second) work.push_back(gep);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(u))
                {
                    // An in-place ctor filling the slot writes it, like a store.
                    if (SretWriteDestination(call) == cur
                        && std::none_of(call->arg_begin() + 1, call->arg_end(),
                               [&](const llvm::Use& arg) { return arg.get() == cur; }))
                        continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(u))
                    if (const llvm::Function* f = call->getCalledFunction(); f != nullptr
                        && (f->getName().starts_with("llvm.dbg.")
                            || f->getName().starts_with("llvm.lifetime.")
                            || f->getName().starts_with("_~")
                            || f->getName().starts_with("__closure_fat_ptr.dtor"))) continue;
                return false;
            }
        }
        return true;
    }

bool LLVMBackend::StoreWritesInterfaceLoc(const llvm::Instruction* st, const llvm::AllocaInst* base,
                                        llvm::ArrayRef<uint64_t> path,
                                        llvm::SmallVectorImpl<uint64_t>& storePath)
{
        // The declaration's zero splat is compiler-emitted storage hygiene, not an assignment of
        // an implementation; hiding it keeps every proof answering what it answered without it.
        if (st->getMetadata(kIfaceDeclSplatMD) != nullptr) return false;
        const auto* store = llvm::dyn_cast<llvm::StoreInst>(st);
        auto* dest = const_cast<llvm::Value*>(store != nullptr ? store->getPointerOperand()
                                                               : SretWriteDestination(st));
        if (dest == nullptr) return false;
        if (ResolveIfaceStorageLoc(dest, storePath) != base) return false;
        const size_t common = std::min(storePath.size(), path.size());
        for (size_t i = 0; i < common; ++i)
            if (storePath[i] != path[i]) return false;
        return true;
    }

const llvm::Constant* LLVMBackend::NullIfaceStoredConstant(const llvm::Value* v)
{
        if (const auto* c = llvm::dyn_cast<llvm::Constant>(v)) return c;
        const auto* call = llvm::dyn_cast<llvm::CallBase>(v);
        if (call == nullptr) return nullptr;
        const llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr || callee->isDeclaration()) return nullptr;
        const llvm::Constant* result = nullptr;
        for (const llvm::BasicBlock& b : *callee)
        {
            const auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(cflat_llvm::GetTerminatorOrNull(&b));
            if (ret == nullptr) continue;
            if (result != nullptr) return nullptr;
            const auto* rv = llvm::dyn_cast_or_null<llvm::Constant>(ret->getReturnValue());
            if (rv == nullptr) return nullptr;
            result = rv;
        }
        return result;
    }

const llvm::Constant* LLVMBackend::NullIfaceWrittenConstant(const llvm::Instruction* write)
{
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(write))
            return NullIfaceStoredConstant(store->getValueOperand());
        return SretCallImage(llvm::dyn_cast<llvm::CallBase>(write));
    }

bool LLVMBackend::NullIfaceStoreAffectsLoc(const llvm::Instruction* st, const llvm::AllocaInst* base,
                                         llvm::ArrayRef<uint64_t> path, bool& leavesNull)
{
        leavesNull = false;
        llvm::SmallVector<uint64_t, 4> storePath;
        if (!StoreWritesInterfaceLoc(st, base, path, storePath)) return false;
        if (storePath.size() > path.size()) return true;
        const llvm::Constant* stored = NullIfaceWrittenConstant(st);
        for (size_t i = storePath.size(); stored != nullptr && i < path.size(); ++i)
            stored = stored->getAggregateElement(static_cast<unsigned>(path[i]));
        leavesNull = (stored != nullptr && stored->isNullValue());
        return true;
    }

std::vector<LLVMBackend::NullIfaceLocFacts> LLVMBackend::CollectNullIfaceLocFacts(
        llvm::Function* F, const std::vector<const PendingNullIfaceDispatch*>& live)
{
        std::vector<NullIfaceLocFacts> facts(live.size());
        for (llvm::BasicBlock& BB : *F)
            for (llvm::Instruction& inst : BB)
            {
                const llvm::Instruction* st = &inst;
                if (!llvm::isa<llvm::StoreInst>(st) && SretWriteDestination(st) == nullptr) continue;
                for (size_t i = 0; i < live.size(); ++i)
                {
                    bool leavesNull = false;
                    if (!NullIfaceStoreAffectsLoc(st, live[i]->Base, live[i]->Path, leavesNull))
                        continue;
                    facts[i].ByBlock[&BB] = { st, leavesNull };
                    if (leavesNull) facts[i].AnyNullWrite = true;
                }
            }
        return facts;
    }

void LLVMBackend::EnsureNullIfaceBlocks(NullIfaceCfgInfo& cfg, llvm::Function* F)
{
        if (cfg.Fn == F) return;
        cfg.Fn = F;
        cfg.Rpo = movedf::ComputeRpoIndex(F);
        cfg.Blocks.clear();
        for (llvm::BasicBlock& BB : *F) if (cfg.Rpo.count(&BB)) cfg.Blocks.push_back(&BB);
        std::sort(cfg.Blocks.begin(), cfg.Blocks.end(),
                  [&](llvm::BasicBlock* a, llvm::BasicBlock* b) { return cfg.Rpo[a] < cfg.Rpo[b]; });
    }

bool LLVMBackend::CrossBlockProvesNullIface(llvm::Function* F, const PendingNullIfaceDispatch& rec,
                                   const NullIfaceLocFacts& facts, NullIfaceCfgInfo& cfg)
{
        if (!facts.AnyNullWrite) return false;   // nothing in F ever proves this location null
        llvm::BasicBlock* anchorBB = rec.Anchor->getParent();
        EnsureNullIfaceBlocks(cfg, F);
        if (!cfg.Rpo.count(anchorBB)) return false;

        // The last write covering the location BEFORE the anchor in its own block decides on
        // its own; that is the same-block proof, which has already run and failed, so reaching
        // here with one means the location is not null at the access.
        for (llvm::Instruction& inst : *anchorBB)
        {
            if (&inst == rec.Anchor) break;
            const llvm::Instruction* st = &inst;
            if (!llvm::isa<llvm::StoreInst>(st) && SretWriteDestination(st) == nullptr) continue;
            bool leavesNull = false;
            if (NullIfaceStoreAffectsLoc(st, rec.Base, rec.Path, leavesNull) && !leavesNull)
                return false;
        }

        llvm::BasicBlock* entry = &F->getEntryBlock();
        std::unordered_map<llvm::BasicBlock*, char> outState;
        auto transfer = [&](llvm::BasicBlock* bb, char in) -> char
        {
            auto fit = facts.ByBlock.find(bb);
            if (fit == facts.ByBlock.end()) return in;
            return fit->second.second ? 1 : 0;
        };
        for (llvm::BasicBlock* bb : cfg.Blocks)
            outState[bb] = transfer(bb, bb == entry ? 0 : 1);

        auto meetIn = [&](llvm::BasicBlock* bb) -> char
        {
            if (bb == entry) return 0;
            bool any = false;
            for (llvm::BasicBlock* p : llvm::predecessors(bb))
            {
                if (!cfg.Rpo.count(p)) continue;
                any = true;
                if (!outState[p]) return 0;
            }
            return any ? 1 : 0;
        };

        // Monotone descent: a block's OUT only ever moves from null to not-null, so this
        // terminates in at most one pass per block. The budget is a pure safety net.
        unsigned budget = static_cast<unsigned>(cfg.Blocks.size()) + 8;
        bool changed = true;
        while (changed)
        {
            if (budget-- == 0) return false;
            changed = false;
            for (llvm::BasicBlock* bb : cfg.Blocks)
            {
                char out = transfer(bb, meetIn(bb));
                if (out != outState[bb]) { outState[bb] = out; changed = true; }
            }
        }
        if (!meetIn(anchorBB)) return false;

        // Blocks whose last covering write leaves the location null - the witnesses the
        // control-dependence test is taken against.
        std::vector<llvm::BasicBlock*> witnesses;
        for (const auto& [bb, f] : facts.ByBlock)
        {
            auto* mut = const_cast<llvm::BasicBlock*>(bb);
            if (f.second && cfg.Rpo.count(mut)) witnesses.push_back(mut);
        }
        if (witnesses.empty()) return false;

        if (!cfg.HaveCd)
        {
            cfg.Cd = nulldf::ControlDependence(cfg.Blocks, &provenNoReturn_);
            cfg.HaveCd = true;
        }
        const nulldf::CdSet& cdAccess = cfg.Cd.Closure(anchorBB);
        for (llvm::BasicBlock* m : witnesses)
            if (!nulldf::IsSubset(cdAccess, cfg.Cd.Closure(m))) return false;
        return true;
    }

bool LLVMBackend::SameBlockProvesNullIface(const PendingNullIfaceDispatch& rec) const
{
        llvm::BasicBlock* bb = rec.Anchor->getParent();
        const llvm::Instruction* last = nullptr;
        llvm::SmallVector<uint64_t, 4> storePath, lastPath;
        bool reachedAnchor = false;
        for (const llvm::Instruction& inst : *bb)
        {
            if (&inst == rec.Anchor) { reachedAnchor = true; break; }
            if (llvm::isa<llvm::StoreInst>(inst) || SretWriteDestination(&inst) != nullptr)
                if (StoreWritesInterfaceLoc(&inst, rec.Base, rec.Path, storePath))
                { last = &inst; lastPath = storePath; }
        }
        if (!reachedAnchor || last == nullptr) return false;
        // A write reaching only PART of the receiver (e.g. just the vtable half of the fat
        // pointer) leaves the rest unaccounted for. A write covering a strict PREFIX of the
        // path - a whole-struct or whole-array store - is a full write of the sub-location.
        if (lastPath.size() > rec.Path.size()) return false;
        const llvm::Constant* stored = NullIfaceWrittenConstant(last);
        for (size_t i = lastPath.size(); stored != nullptr && i < rec.Path.size(); ++i)
            stored = stored->getAggregateElement(static_cast<unsigned>(rec.Path[i]));
        return stored != nullptr && stored->isNullValue();
    }

static std::string SpellPendingNullIfaceName(const LLVMBackend& compiler,
                                             const std::string& name)
{
        return SpellType(compiler, LLVMBackend::TypeAndValue{ .TypeName = name });
    }

void LLVMBackend::ReportNullIfaceAccess(const PendingNullIfaceDispatch& rec)
{
        SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
        if (rec.Role == NullSlotRole::ClosureCall)
            LogError(std::format("call through '{}', which is null here", rec.VarName));
        else if (rec.Role == NullSlotRole::ClosureCapture)
            LogError(std::format("'{}' is captured before it is assigned", rec.VarName));
        // One wording per role. "last set to null" covers BOTH origins the proof accepts:
        // an `= default` / `= nullptr` initializer, and a reassignment to null.
        else if (rec.IsField)
            LogError(std::format(
                "member access on null interface value '{}' - '{}' has not been assigned an "
                "implementation since it was last set to null, so '{}.{}' would resolve its "
                "address through a null '{}' vtable; assign one before the access, or write "
                "'{}?.{}' to skip it when null",
                rec.VarName, rec.VarName, rec.VarName, rec.MemberName,
                SpellPendingNullIfaceName(*this, rec.IfaceName),
                rec.VarName, rec.MemberName));
        else
            LogError(std::format(
                "method call on null interface value '{}' - '{}' has not been assigned an "
                "implementation since it was last set to null, so '{}.{}()' would dispatch "
                "through a null '{}' vtable; assign one before the call, or write '{}?.{}()' "
                "to skip it when null",
                rec.VarName, rec.VarName, rec.VarName, rec.MemberName,
                SpellPendingNullIfaceName(*this, rec.IfaceName),
                rec.VarName, rec.MemberName));
    }

void LLVMBackend::ReportNullIfaceUninitAccess(const PendingNullIfaceDispatch& rec)
{
        SetSourceLocation(static_cast<size_t>(rec.Line), static_cast<size_t>(rec.Col));
        // Honest wording: nothing set this to null, it was never assigned an implementation at
        // all - a different fact from ReportNullIfaceAccess's "last set to null".
        if (rec.IsField)
            LogError(std::format(
                "member access on uninitialized interface value '{}' - '{}' is never assigned an "
                "implementation before this access, so '{}.{}' would resolve its address through "
                "an uninitialized '{}' vtable; assign one before the access",
                rec.VarName, rec.VarName, rec.VarName, rec.MemberName,
                SpellPendingNullIfaceName(*this, rec.IfaceName)));
        else
            LogError(std::format(
                "method call on uninitialized interface value '{}' - '{}' is never assigned an "
                "implementation before this call, so '{}.{}()' would dispatch through an "
                "uninitialized '{}' vtable; assign one before the call",
                rec.VarName, rec.VarName, rec.VarName, rec.MemberName,
                SpellPendingNullIfaceName(*this, rec.IfaceName)));
    }

void LLVMBackend::RunNullIfaceDispatchCheck(llvm::Function* F)
{
        if (!F) return;
        auto it = pendingNullIfaceDispatch_.find(F);
        if (it == pendingNullIfaceDispatch_.end()) return;
        std::vector<PendingNullIfaceDispatch> pending = std::move(it->second);
        pendingNullIfaceDispatch_.erase(it);

        // Escape hatch: skip the diagnostic entirely without a rebuild if it ever misfires.
        const char* off = std::getenv("CFLAT_NULL_IFACE_OFF");
        if (off && off[0] != '\0') return;
        // Second hatch for the cross-block half alone, so it can be disabled without also
        // giving up the straight-line proof.
        const char* xoff = std::getenv("CFLAT_NULL_IFACE_XBLOCK_OFF");
        const bool crossBlockOn = !(xoff && xoff[0] != '\0');
        // Third hatch for the never-initialised check alone - a different question from the
        // two above, so it gets its own toggle rather than sharing either one's.
        const char* uoff = std::getenv("CFLAT_NULL_IFACE_UNINIT_OFF");
        const bool uninitOn = !(uoff && uoff[0] != '\0');

        std::vector<const PendingNullIfaceDispatch*> live;
        for (const auto& rec : pending)
        {
            if (rec.Base == nullptr || rec.Anchor == nullptr) continue;
            llvm::BasicBlock* bb = rec.Anchor->getParent();
            if (bb == nullptr || bb->getParent() != F) continue;
            if (rec.Base->getFunction() != F) continue;
            if (!InterfaceSlotIsFrameLocal(rec.Base)) continue;
            live.push_back(&rec);
        }
        if (live.empty()) return;

        // Needed by both the cross-block proof and the never-initialised check, so it runs
        // unconditionally - crossBlockOn only gates whether its own proof is consulted.
        std::vector<NullIfaceLocFacts> facts = CollectNullIfaceLocFacts(F, live);
        NullIfaceCfgInfo cfg;

        for (size_t i = 0; i < live.size(); ++i)
        {
            const PendingNullIfaceDispatch& rec = *live[i];
            bool proven = SameBlockProvesNullIface(rec);
            if (!proven && crossBlockOn)
                proven = CrossBlockProvesNullIface(F, rec, facts[i], cfg);
            if (proven) { ReportNullIfaceAccess(rec); continue; }

            // Never-initialised: the whole receiver (empty path) has no covering store anywhere
            // in the function. MUST-uninit: any store on any path already populated ByBlock.
            if (uninitOn && rec.Role == NullSlotRole::Interface && rec.Path.empty()
                && facts[i].ByBlock.empty())
            {
                // The declaration witness sits in the entry block, whose CD set is empty, so
                // require the access itself to be control-dependent on nothing (i.e. reached
                // unconditionally) before reporting - a guarded access may legitimately never run.
                EnsureNullIfaceBlocks(cfg, F);
                llvm::BasicBlock* ab = rec.Anchor->getParent();
                if (!cfg.Rpo.count(ab)) continue;
                if (!cfg.HaveCd)
                {
                    cfg.Cd = nulldf::ControlDependence(cfg.Blocks, &provenNoReturn_);
                    cfg.HaveCd = true;
                }
                if (cfg.Cd.Closure(ab).empty()) ReportNullIfaceUninitAccess(rec);
            }
        }
    }

bool LLVMBackend::InterfaceGlobalNeverWritten(const llvm::GlobalVariable* gv) const
{
        llvm::SmallPtrSet<const llvm::Value*, 16> seen;
        llvm::SmallVector<const llvm::Value*, 16> work;
        seen.insert(gv);
        work.push_back(gv);
        unsigned budget = 1024;
        while (!work.empty())
        {
            if (budget-- == 0) return false;
            const llvm::Value* cur = work.pop_back_val();
            for (const llvm::User* u : cur->users())
            {
                if (llvm::isa<llvm::LoadInst>(u)) continue;
                if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(u))
                {
                    if (seen.insert(gep).second) work.push_back(gep);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(u))
                    if (const llvm::Function* f = call->getCalledFunction(); f != nullptr
                        && (f->getName().starts_with("llvm.dbg.")
                            || f->getName().starts_with("llvm.lifetime."))) continue;
                return false;
            }
        }
        return true;
    }

void LLVMBackend::RunNullIfaceGlobalCheck()
{
        std::vector<PendingNullIfaceGlobalAccess> pending;
        pending.swap(pendingNullIfaceGlobal_);
        if (pending.empty() || module == nullptr) return;

        // Escape hatches: the shared one, plus a third for the global half alone.
        const char* off = std::getenv("CFLAT_NULL_IFACE_OFF");
        if (off && off[0] != '\0') return;
        const char* goff = std::getenv("CFLAT_NULL_IFACE_GLOBAL_OFF");
        if (goff && goff[0] != '\0') return;

        // Interop caveat, handled rather than documented away: cflat globals get ExternalLinkage,
        // so a user C translation unit or a bound import library could write one with no store
        // anywhere in this module, which would make fact 1 false. Skip the whole check whenever
        // user C code is linked in. System frameworks and libc are not user code and cannot name
        // a cflat global, so they do not count.
        if (!cObjectFiles_.empty() || !cLinkLibs_.empty() || positionalCSource_) return;

        std::unordered_map<const llvm::GlobalVariable*, bool> neverWritten;
        std::unordered_map<llvm::Function*, NullIfaceCfgInfo> cfgs;
        for (const auto& rec : pending)
        {
            auto* gv = llvm::dyn_cast_or_null<llvm::GlobalVariable>(NullIfaceHandleValue(rec.Global));
            auto* anchor = llvm::dyn_cast_or_null<llvm::Instruction>(NullIfaceHandleValue(rec.Anchor));
            if (gv == nullptr || anchor == nullptr) continue;
            if (gv->getParent() != module.get()) continue;
            llvm::BasicBlock* bb = anchor->getParent();
            if (bb == nullptr) continue;
            llvm::Function* F = bb->getParent();
            if (F == nullptr || F->isDeclaration() || F->empty()) continue;
            if (F->getParent() != module.get()) continue;

            // Fact 1. An extern declaration has no initializer and is never proven. For a
            // sub-object receiver, walk the constant path into the initializer the same way
            // SameBlockProvesNullIface walks a store's constant - anything that does not
            // resolve (a non-constant-aggregate initializer, an out-of-range index) accepts.
            const llvm::Constant* init = GlobalConstantValue(gv);
            for (size_t i = 0; init != nullptr && i < rec.Path.size(); ++i)
                init = init->getAggregateElement(static_cast<unsigned>(rec.Path[i]));
            if (init == nullptr || !init->isNullValue()) continue;
            auto nw = neverWritten.find(gv);
            if (nw == neverWritten.end())
            {
                // Proving a global is never written must see EVERY writer, so a lazily
                // loaded core module has to be materialized first - a materialized-only
                // survey could miss a core-body store and report a false positive.
                MaterializeCoreIfLazy();
                nw = neverWritten.emplace(gv, InterfaceGlobalNeverWritten(gv)).first;
            }
            if (!nw->second) continue;

            // Fact 2. Witness = entry block, so this asks that the access be reached on every
            // path through the function - exactly what a guard around it makes false.
            NullIfaceCfgInfo& cfg = cfgs[F];
            EnsureNullIfaceBlocks(cfg, F);
            llvm::BasicBlock* entry = &F->getEntryBlock();
            if (!cfg.Rpo.count(bb) || !cfg.Rpo.count(entry)) continue;
            if (!cfg.HaveCd)
            {
                cfg.Cd = nulldf::ControlDependence(cfg.Blocks, &provenNoReturn_);
                cfg.HaveCd = true;
            }
            if (!nulldf::IsSubset(cfg.Cd.Closure(bb), cfg.Cd.Closure(entry))) continue;

            PendingNullIfaceDispatch out;
            out.Anchor = anchor;
            out.VarName = rec.VarName;
            out.MemberName = rec.MemberName;
            out.IfaceName = rec.IfaceName;
            out.IsField = rec.IsField;
            out.Line = rec.Line;
            out.Col = rec.Col;
            ReportNullIfaceAccess(out);   // LogError THROWS - nothing after this runs
        }
    }

void LLVMBackend::RunMoveDataflow()
{
        llvm::TimeTraceScope moveDfScope("MoveDataflow");
        // Module end: no aggregate body will appear after this point.
        ReportUnresolvedProvisionalDeclarations();

        // Sweep any function whose null-state log was not consumed at end-of-body (lambdas and
        // synthesized bodies do not go through the named-function completion point).
        if (module)
            for (auto& F : *module)
                if (!F.isDeclaration() && !F.empty()) RunNullDerefDataflow(&F);
        nullEventLog_.clear();
        pendingIndirectNullSets_.clear();
        fieldMoveSites_.clear();
        expressionEntrySeqs_.clear();
        lastEntrySeqNote_ = {};

        // Leftover pending return-dangle checks belong to a function this pass never saw
        // consumed at end-of-body - by module end interfaceBoxRecords_ no longer describes
        // that function (it is cleared/parked per-function), so the ledger lookups the check
        // depends on would be answering for the WRONG function. Drop them unanalyzed (accept).
        pendingReturnDangleChecks_.clear();
        endedOwners_.clear();

        // Leftover null-interface dispatch records belong to a body that never reached the
        // end-of-body hook (a lambda, a synthesized body, or an erased global-init temp
        // function whose blocks are gone). Drop them unanalyzed - accept, never reject.
        pendingNullIfaceDispatch_.clear();

        // The GLOBAL-receiver half, by contrast, can only be answered here: the whole-module
        // "never assigned" fact needs every function emitted. LogError throws out of this.
        RunNullIfaceGlobalCheck();

        // Escape hatch: skip the pass entirely without a rebuild if it ever misfires.
        const char* off = std::getenv("CFLAT_MOVE_DF_OFF");
        if (off && off[0] != '\0')
        {
            moveEventLog_.clear();
            aliasOriginCalls_.clear();
            aliasOriginBindings_.clear();
            aliasOriginFunctions_.clear();
            aliasOriginKills_.clear();
            return;
        }

        const char* gate = std::getenv("CFLAT_MOVE_DF_VERIFY");
        bool verify = gate && gate[0] != '\0';

        movedf::Divergence earliest;
        bool haveEarliest = false;
        int total = 0;
        if (module)
        {
            for (auto& F : *module)
            {
                if (F.isDeclaration() || F.empty()) continue;
                auto it = moveEventLog_.find(&F);
                if (it == moveEventLog_.end()) continue;
                auto diverged = movedf::AnalyzeFunction(&F, it->second);
                total += (int)diverged.size();
                for (const auto& d : diverged)
                {
                    if (verify)
                        fprintf(stderr, "MOVE-DF: %s: maybe-moved use of '%s' at %d:%d\n",
                                F.getName().str().c_str(), d.path.c_str(), d.line, d.col);
                    // Only report a use with a real source location; pick globally earliest.
                    if (d.line <= 0) continue;
                    if (!haveEarliest || d.line < earliest.line ||
                        (d.line == earliest.line && d.col < earliest.col))
                        { earliest = d; haveEarliest = true; }
                }
            }
        }
        if (verify)
            fprintf(stderr, "MOVE-DF: summary: %d maybe-moved use(s)\n", total);

        // Clear BEFORE LogError - it throws, so this is the only reliable clear point on the
        // single-file CLI path (ResetForReanalysis also clears, but may not be reached here).
        moveEventLog_.clear();
        const std::string aliasOriginMessage = haveEarliest
            ? AliasOriginDivergenceMessage(earliest.path) : std::string();
        aliasOriginCalls_.clear();
        aliasOriginBindings_.clear();
        aliasOriginFunctions_.clear();
        aliasOriginKills_.clear();

        if (haveEarliest)
        {
            SetSourceLocation(earliest.line, earliest.col);
            if (!aliasOriginMessage.empty())
                LogError(aliasOriginMessage);
            else
                LogError(std::format(
                    "use of moved variable '{}' (moved on an earlier loop iteration)", earliest.path));
        }
    }

void LLVMBackend::MarkVariableOwningString(const std::string& name)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                { (*it).IsOwningString = true; return; }
            if (auto* it = frame.FindVisibleArgument(name))
                { (*it).IsOwningString = true; return; }
        }
    }

LLVM_ATTRIBUTE_NOINLINE void MergeStackCharBufferBorrowState(
    LLVMBackend::NamedVariable& variable,
    const LLVMBackend::MovedStateSnapshot::StackCharBufferBorrowState& first,
    const LLVMBackend::MovedStateSnapshot::StackCharBufferBorrowState& second)
{
        const LLVMBackend::MovedStateSnapshot::StackCharBufferBorrowState* borrowed = nullptr;
        if (first.borrowed) borrowed = &first;
        if (second.borrowed && (borrowed == nullptr
            || second.scopeDepth > borrowed->scopeDepth))
            borrowed = &second;
        variable.StackCharBufferBorrow = borrowed != nullptr;
        if (borrowed != nullptr && !borrowed->source.empty())
            variable.RareFields.mut().StackCharBufferSource = borrowed->source;
        else if (variable.RareFields.engaged()) variable.RareFields.mut().StackCharBufferSource.clear();
        variable.StackCharBufferScopeDepth = borrowed != nullptr ? borrowed->scopeDepth : 0;
    }

const LLVMBackend::MovedStateSnapshot::Entry* LLVMBackend::MovedStateSnapshot::Reader::Find(
    const std::string& name, const llvm::Value* storage)
{
        if (next_ < entries_.size() && entries_[next_].storage == storage && entries_[next_].name == name)
            return &entries_[next_++];
        // A variable declared since, or a scope map that rehashed: keep the place and look it up.
        if (!indexed_)
        {
            indexed_ = true;
            for (const Entry& entry : entries_)
            {
                if (entry.storage != nullptr) byStorage_[entry.storage] = &entry;
                byName_.emplace(entry.name, &entry);
            }
        }
        // Names that share storage (`alias B b = a;`) keep their own state, so the name counts too.
        const Entry* found = nullptr;
        const Entry* sameName = nullptr;
        const auto [first, last] = byName_.equal_range(name);
        for (auto it = first; it != last; ++it)
        {
            if (it->second->storage == storage) found = std::max(found, it->second);
            // Another storage is another variable: one shadows the other.
            else if (storage == nullptr || it->second->storage == nullptr)
                sameName = std::max(sameName, it->second);
        }
        if (found == nullptr && storage != nullptr) found = byStorage_.lookup(storage);
        if (found == nullptr) found = sameName;
        // Resume after a hit, so one reordered scope does not put every later one through the index.
        if (found != nullptr) next_ = static_cast<size_t>(found - entries_.data()) + 1;
        return found;
}

LLVMBackend::MovedStateSnapshot LLVMBackend::SaveMovedState() const
{
        MovedStateSnapshot state;
        size_t variableCount = 0;
        for (const auto& frame : stackNamedVariable)
            variableCount += frame.functionArgument.size() + frame.namedVariable.size();
        state.entries.reserve(variableCount);
        auto saveOne = [&](const std::string& name, const NamedVariable& nv) {
            auto& entry = state.entries.emplace_back();
            entry.name = name;
            entry.storage = nv.Storage;
            entry.moved = nv.IsMoved;
            entry.pointeeMoved = nv.PointeeMove;
            entry.pointeeMoveBlock = nv.RarePtrs.get().PointeeMoveBlock;
            if (!nv.MayPointToBorrowedAddress && !nv.StackCharBufferBorrow
                && nv.MovedFields.get().empty() && nv.BorrowedAddressFields.get().empty())
                return;
            auto variableState = std::make_shared<MovedStateSnapshot::VariableState>();
            variableState->movedFields = nv.MovedFields;
            variableState->mayPointToBorrowedAddress = nv.MayPointToBorrowedAddress;
            variableState->borrowedAddressFields = nv.BorrowedAddressFields;
            if (nv.StackCharBufferBorrow)
                variableState->stackCharBufferBorrow = {
                    true, nv.RareFields.get().StackCharBufferSource, nv.StackCharBufferScopeDepth};
            entry.state = std::move(variableState);
        };
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [name, nv] : frame.functionArgument) saveOne(name, nv);
            for (const auto& [name, nv] : frame.namedVariable) saveOne(name, nv);
        }
        return state;
    }

void LLVMBackend::RestoreMovedState(const MovedStateSnapshot& state)
{
        MovedStateSnapshot::Reader reader(state);
        auto restoreOne = [&](const std::string& name, NamedVariable& nv) {
            const auto* entry = reader.Find(name, nv.Storage);
            if (entry == nullptr) return;
            nv.IsMoved = entry->moved;
            nv.PointeeMove = entry->pointeeMoved;
            nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, entry->pointeeMoveBlock);
            const auto& saved = entry->State();
            if (!saved.movedFields.empty() || !nv.MovedFields.get().empty())
                nv.MovedFields = saved.movedFields;
            nv.MayPointToBorrowedAddress = saved.mayPointToBorrowedAddress;
            if (!saved.borrowedAddressFields.empty() || !nv.BorrowedAddressFields.get().empty())
                nv.BorrowedAddressFields = saved.borrowedAddressFields;
            if (saved.stackCharBufferBorrow.borrowed)
            {
                nv.StackCharBufferBorrow = true;
                nv.RareFields.mut().StackCharBufferSource = saved.stackCharBufferBorrow.source;
                nv.StackCharBufferScopeDepth = saved.stackCharBufferBorrow.scopeDepth;
            }
            else if (nv.StackCharBufferBorrow)
            {
                nv.StackCharBufferBorrow = false;
                if (nv.RareFields.engaged()) nv.RareFields.mut().StackCharBufferSource.clear();
                nv.StackCharBufferScopeDepth = 0;
            }
        };
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [name, nv] : frame.functionArgument) restoreOne(name, nv);
            for (auto& [name, nv] : frame.namedVariable) restoreOne(name, nv);
        }
    }

void LLVMBackend::MergeMovedStateInto(const MovedStateSnapshot& state)
{
        MovedStateSnapshot::Reader reader(state);
        auto mergeOne = [&](const std::string& name, NamedVariable& nv) {
            const auto* entry = reader.Find(name, nv.Storage);
            if (entry == nullptr) return;
            const bool currentMoved = nv.IsMoved;
            const bool currentPointeeMove = nv.PointeeMove;
            llvm::BasicBlock* currentPointeeBlock = nv.RarePtrs.get().PointeeMoveBlock;
            const bool otherMoved = entry->moved;
            const bool otherPointeeMove = entry->pointeeMoved;
            llvm::BasicBlock* otherPointeeBlock = entry->pointeeMoveBlock;
            nv.IsMoved = currentMoved || otherMoved;
            nv.PointeeMove = nv.IsMoved
                && (!currentMoved || currentPointeeMove)
                && (!otherMoved || otherPointeeMove);
            if (nv.RarePtrs.engaged()) nv.RarePtrs.mut().PointeeMoveBlock = nullptr;
            if (nv.PointeeMove)
            {
                if (!currentMoved)
                    nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, otherPointeeBlock);
                else if (!otherMoved)
                    nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, currentPointeeBlock);
                else if (currentPointeeBlock == otherPointeeBlock)
                    nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, otherPointeeBlock);
            }
            const auto& saved = entry->State();
            if (!saved.movedFields.empty() || !nv.MovedFields.get().empty())
                nv.MovedFields = movedf::MergeFieldPaths(nv.MovedFields, saved.movedFields);
            nv.MayPointToBorrowedAddress = nv.MayPointToBorrowedAddress
                || saved.mayPointToBorrowedAddress;
            if (!saved.borrowedAddressFields.empty())
                MergeBorrowedAddressFields(nv.BorrowedAddressFields.mut(), saved.borrowedAddressFields);
            if (saved.stackCharBufferBorrow.borrowed)
            {
                const MovedStateSnapshot::StackCharBufferBorrowState current{
                    nv.StackCharBufferBorrow, nv.RareFields.get().StackCharBufferSource,
                    nv.StackCharBufferScopeDepth};
                MergeStackCharBufferBorrowState(nv, current, saved.stackCharBufferBorrow);
            }
        };
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [name, nv] : frame.functionArgument) mergeOne(name, nv);
            for (auto& [name, nv] : frame.namedVariable) mergeOne(name, nv);
        }
    }

void LLVMBackend::PushMovedStateMergeSnapshot()
{
        if (!movedStateMergeStack_)
            movedStateMergeStack_ = std::make_unique<std::vector<MovedStateSnapshot>>();
        movedStateMergeStack_->push_back(SaveMovedState());
    }

void LLVMBackend::MergeMovedStateMergeSnapshot()
{
        if (!movedStateMergeStack_ || movedStateMergeStack_->empty()) return;
        MergeMovedStateInto(movedStateMergeStack_->back());
        movedStateMergeStack_->pop_back();
    }

void LLVMBackend::DiscardMovedStateMergeSnapshot()
{
        if (movedStateMergeStack_ && !movedStateMergeStack_->empty())
            movedStateMergeStack_->pop_back();
    }

void LLVMBackend::MergeMovedStates(const MovedStateSnapshot& thenState,
                          const MovedStateSnapshot& elseState)
{
        MovedStateSnapshot::Reader thenReader(thenState);
        MovedStateSnapshot::Reader elseReader(elseState);
        auto mergeOne = [&](const std::string& name, NamedVariable& nv) {
            const auto* t = thenReader.Find(name, nv.Storage);
            const auto* e = elseReader.Find(name, nv.Storage);
            if (t != nullptr && e != nullptr)
            {
                const bool thenMoved = t->moved;
                const bool elseMoved = e->moved;
                const bool thenPointeeMove = t->pointeeMoved;
                const bool elsePointeeMove = e->pointeeMoved;
                nv.IsMoved = thenMoved || elseMoved;
                nv.PointeeMove = nv.IsMoved
                    && (!thenMoved || thenPointeeMove)
                    && (!elseMoved || elsePointeeMove);
                if (nv.RarePtrs.engaged()) nv.RarePtrs.mut().PointeeMoveBlock = nullptr;
                if (nv.PointeeMove)
                {
                    llvm::BasicBlock* thenBlock = t->pointeeMoveBlock;
                    llvm::BasicBlock* elseBlock = e->pointeeMoveBlock;
                    if (thenMoved && elseMoved)
                    {
                        if (thenBlock == elseBlock)
                            nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, thenBlock);
                    }
                    else if (thenMoved)
                        nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, thenBlock);
                    else
                        nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::PointeeMoveBlock, elseBlock);
                }
            }
            else if (t != nullptr || e != nullptr)
            {
                nv.IsMoved = (t != nullptr && t->moved)
                    || (e != nullptr && e->moved);
                nv.PointeeMove = false;
                if (nv.RarePtrs.engaged()) nv.RarePtrs.mut().PointeeMoveBlock = nullptr;
            }
            if (t != nullptr && e != nullptr)
            {
                const auto& tf = t->State();
                const auto& ef = e->State();
                if (!tf.movedFields.empty() || !ef.movedFields.empty() || !nv.MovedFields.get().empty())
                    nv.MovedFields = movedf::MergeFieldPaths(tf.movedFields, ef.movedFields);
                nv.MayPointToBorrowedAddress = tf.mayPointToBorrowedAddress
                    || ef.mayPointToBorrowedAddress;
                if (!tf.borrowedAddressFields.empty() || !ef.borrowedAddressFields.empty()
                    || !nv.BorrowedAddressFields.get().empty())
                {
                    nv.BorrowedAddressFields = tf.borrowedAddressFields;
                    MergeBorrowedAddressFields(nv.BorrowedAddressFields.mut(), ef.borrowedAddressFields);
                }
                if (tf.stackCharBufferBorrow.borrowed
                    || ef.stackCharBufferBorrow.borrowed)
                    MergeStackCharBufferBorrowState(
                        nv, tf.stackCharBufferBorrow,
                        ef.stackCharBufferBorrow);
                else if (nv.StackCharBufferBorrow)
                {
                    nv.StackCharBufferBorrow = false;
                    if (nv.RareFields.engaged()) nv.RareFields.mut().StackCharBufferSource.clear();
                    nv.StackCharBufferScopeDepth = 0;
                }
            }
        };
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [name, nv] : frame.functionArgument) mergeOne(name, nv);
            for (auto& [name, nv] : frame.namedVariable) mergeOne(name, nv);
        }
    }

llvm::GlobalVariable* LLVMBackend::GetGlobalVariable(const std::string& name)
{
        auto result = globalNamedVariable.find(name);
        if (result != globalNamedVariable.end())
        {
            return result->second;
        }

        return nullptr;
    }

llvm::Value* LLVMBackend::GlobalVariableStorage(const std::string& name) const
{
        auto it = globalNamedVariable.find(name);
        return it != globalNamedVariable.end() ? it->second : nullptr;
    }

LLVMBackend::NamedVariable LLVMBackend::GetGlobalVariableNV(const std::string& name) const
{
        auto gIt = globalNamedVariable.find(name);
        if (gIt == globalNamedVariable.end())
            return {};

        NamedVariable nv;
        nv.Storage  = gIt->second;
        nv.BaseType = gIt->second->getValueType();

        auto tvIt = globalVariableTypes.find(name);
        if (tvIt != globalVariableTypes.end())
            nv.TypeAndValue = tvIt->second;

        if (auto* length = gIt->second->getMetadata("cflat.array-view.length");
            length != nullptr && length->getNumOperands() == 1)
            if (auto* value = llvm::dyn_cast<llvm::ValueAsMetadata>(length->getOperand(0));
                value != nullptr)
                nv.RawArrayLengthStorage = value->getValue();
        if (auto* fixed = gIt->second->getMetadata("cflat.array-view.fixed");
            fixed != nullptr && fixed->getNumOperands() == 1)
            if (auto* value = llvm::dyn_cast<llvm::MDString>(fixed->getOperand(0));
                value != nullptr)
            {
                nv.ViewOfFixedArrayStorage = true;
                const std::string sourceName = value->getString().str();
                if (!sourceName.empty() || nv.RareFields.engaged())
                    nv.RareFields.mut().ViewOfFixedArraySourceName = sourceName;
            }

        return nv;
    }

LLVMBackend::TypeAndValue LLVMBackend::CxxReferenceReferentType(const TypeAndValue& slot) const
{
        if (!slot.IsAlias || !slot.Pointer) return slot;
        // The referent of a reference slot: one pointer level fewer, no alias / reference shape.
        TypeAndValue referent = slot;
        referent.Pointer = slot.PointerDepth >= 1;
        referent.ElemPointer = slot.PointerDepth >= 2;
        referent.IsAlias = false;
        referent.IsCxxRefToPointer = false;
        referent.DropCxxRef();
        referent.IsRvalueRef = false; // a named T&& is an lvalue
        referent.SetCxxConstRef(slot.CxxConstRef() && !referent.Pointer);
        return referent;
}

void LLVMBackend::RebaseCxxReferenceGlobal(NamedVariable& nv)
{
        const TypeAndValue slot = nv.TypeAndValue;
        // Only a C++ reference slot holds the address of its referent. A CFlat `alias T*` global
        // holds the pointer value itself (like a `T*` global), so it is read as is.
        if (!slot.IsAlias || !slot.Pointer || !slot.IsCxxRef() || nv.Storage == nullptr) return;
        // The slot's value is the referent's address: load it, then the referent when it has a value.
        TypeAndValue referent = slot;
        referent.Pointer = slot.PointerDepth >= 1;
        referent.ElemPointer = slot.PointerDepth >= 2;
        referent.IsAlias = false;
        referent.IsCxxRefToPointer = false;
        llvm::Type* referentLLVM = GetType(referent);
        nv.Storage = CreateLoad(builder->getPtrTy(), nv.Storage);
        // APGARF: a C++ function reference's Storage is already its code address; a function has no value to load.
        const bool functionReferent = slot.IsFunctionPointer && !slot.IsCxxRefToPointer;
        if (referentLLVM->isStructTy() && !referentLLVM->isSized())
            nv.Primary = nullptr;
        else if (functionReferent)
            nv.Primary = nv.Storage;
        else
            nv.Primary = CreateLoad(referentLLVM, nv.Storage);
        nv.BaseType = referentLLVM;
        nv.TypeAndValue = CxxReferenceReferentType(slot);
}

llvm::Constant* LLVMBackend::GetPlatformConstant()
{
        return llvm::ConstantInt::get(llvm::Type::getInt32Ty(*context), platformValue);
    }

void LLVMBackend::SetCompileTimeMacro(const std::string& name, llvm::Constant* value, const std::string& type)
{
        compileTimeMacros[name] = {name, value, type};
    }

void LLVMBackend::SetCxxConstGlobalInt(const std::string& name, const TypeAndValue& type,
                                       const llvm::Constant* init, int64_t value)
{
    // The declared type gives the folders the width and sign (`4000000000u` is not -294967296).
    const auto* integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(init);
    if (integer == nullptr || integer->getBitWidth() > 64 || type.Pointer) SetConstGlobalInt(name, value);
    else
    {
        // An enum constant folds at its promoted type, else at its underlying type.
        const std::string promoted = CxxEnumPromotedTypeName(type.TypeName);
        const std::string& backing = type.Rare.get().EnumBacking;
        SetConstGlobalInt(name, value,
            !promoted.empty() ? promoted : backing.empty() ? type.TypeName : backing);
    }
}

void LLVMBackend::SetConstGlobalInt(const std::string& name, int64_t value, const std::string& typeName)
{
        constGlobalInts_[name] = value;
        if (typeName.empty()) constGlobalIntTypes_.erase(name);
        else constGlobalIntTypes_[name] = typeName;
    }

void LLVMBackend::EraseConstGlobalInt(const std::string& name)
{
        constGlobalInts_.erase(name);
        constGlobalIntTypes_.erase(name);
    }

void LLVMBackend::RecordNamespaceGlobalSite(const std::string& key, antlr4::ParserRuleContext* declarator)
{
        const auto* source = declarator->getStart()->getTokenSource();
        const size_t index = declarator->getStop()->getTokenIndex();
        auto [it, added] = namespaceGlobalSites_.try_emplace(key, source, index);
        // A reopened namespace keeps the first declaration of this file.
        if (!added && (it->second.first != source || index < it->second.second))
            it->second = { source, index };
    }

bool LLVMBackend::NamespaceGlobalHidesAt(const std::string& key, antlr4::ParserRuleContext* use) const
{
        auto it = namespaceGlobalSites_.find(key);
        return it != namespaceGlobalSites_.end() && it->second.first == use->getStart()->getTokenSource()
            && use->getStart()->getTokenIndex() > it->second.second;
    }

std::string LLVMBackend::GetConstGlobalIntType(const std::string& name) const
{
        auto it = constGlobalIntTypes_.find(name);
        return it == constGlobalIntTypes_.end() ? std::string{} : it->second;
    }

void LLVMBackend::SetSourceOrderedIfConstDecision(
    const CFlatParser::IfConstDeclarationContext* ctx, int decision)
{
        if (ctx != nullptr) sourceOrderedIfConstDecisions_[ctx] = decision;
    }

std::optional<int> LLVMBackend::GetSourceOrderedIfConstDecision(
    const CFlatParser::IfConstDeclarationContext* ctx) const
{
        auto it = sourceOrderedIfConstDecisions_.find(ctx);
        if (it == sourceOrderedIfConstDecisions_.end()) return std::nullopt;
        return it->second;
    }

bool LLVMBackend::TryGetConstGlobalInt(const std::string& name, int64_t& out) const
{
        auto it = constGlobalInts_.find(name);
        if (it == constGlobalInts_.end()) return false;
        out = it->second;
        return true;
    }

void LLVMBackend::SetScanTimeGlobalVariableType(const std::string& name, const TypeAndValue& type)
{
        if (!name.empty()) scanTimeGlobalVariableTypes_[name] = type;
    }

std::optional<LLVMBackend::TypeAndValue> LLVMBackend::GetScanTimeGlobalVariableType(
    const std::string& name) const
{
        auto it = scanTimeGlobalVariableTypes_.find(name);
        if (it == scanTimeGlobalVariableTypes_.end()) return std::nullopt;
        return it->second;
    }

void LLVMBackend::PushScanTimeVariableTypeScope()
{
        scanTimeVariableTypeScopes_.emplace_back();
    }

void LLVMBackend::PopScanTimeVariableTypeScope()
{
        if (!scanTimeVariableTypeScopes_.empty()) scanTimeVariableTypeScopes_.pop_back();
    }

void LLVMBackend::SetScanTimeVariableType(const std::string& name, const TypeAndValue& type)
{
        if (name.empty()) return;
        if (scanTimeVariableTypeScopes_.empty())
            scanTimeGlobalVariableTypes_[name] = type;
        else
            scanTimeVariableTypeScopes_.back()[name] = type;
    }

std::optional<LLVMBackend::TypeAndValue> LLVMBackend::GetScanTimeVariableType(
    const std::string& name) const
{
        for (auto scope = scanTimeVariableTypeScopes_.rbegin();
             scope != scanTimeVariableTypeScopes_.rend(); ++scope)
        {
            auto it = scope->find(name);
            if (it != scope->end()) return it->second;
        }
        return std::nullopt;
    }

void LLVMBackend::SetConstGlobalFP(const std::string& name)
{
        if (!name.empty()) constGlobalFPs_.insert(name);
    }

bool LLVMBackend::IsConstGlobalFP(const std::string& name) const
{
        return constGlobalFPs_.count(name) != 0;
    }

void LLVMBackend::SetPlatformMacros()
{
        auto i32 = llvm::Type::getInt32Ty(*context);
        SetCompileTimeMacro("__PLATFORM__", llvm::ConstantInt::get(i32, platformValue),            "int");
        SetCompileTimeMacro("__WIN64__",    llvm::ConstantInt::get(i32, platformValue == 64 ? 1 : 0), "int");
        SetCompileTimeMacro("__WIN32__",    llvm::ConstantInt::get(i32, platformValue == 32 ? 1 : 0), "int");
        SetCompileTimeMacro("__WINDOWS__",  llvm::ConstantInt::get(i32, targetWindows_ ? 1 : 0),   "int");
        // POSIX/Linux/macOS counterparts for the non-Windows targets. Both Linux
        // and macOS are POSIX; __LINUX__ and __MACOS__ are mutually exclusive and
        // select the os.posix.cb vs os.macos.cb core library in os.cb.
        const bool macos = targetMacOS_;
        const bool linux = !targetWindows_ && !macos;
        SetCompileTimeMacro("__POSIX__",    llvm::ConstantInt::get(i32, targetWindows_ ? 0 : 1),   "int");
        SetCompileTimeMacro("__LINUX__",    llvm::ConstantInt::get(i32, linux ? 1 : 0),            "int");
        SetCompileTimeMacro("__MACOS__",    llvm::ConstantInt::get(i32, macos ? 1 : 0),            "int");
        SetCompileTimeMacro("__DARWIN__",   llvm::ConstantInt::get(i32, macos ? 1 : 0),            "int");
        // Target architecture: every prior target was x86; arm64 is macOS-only for now.
        SetCompileTimeMacro("__X86__",      llvm::ConstantInt::get(i32, targetArm64_ ? 0 : 1),     "int");
        SetCompileTimeMacro("__ARM64__",    llvm::ConstantInt::get(i32, targetArm64_ ? 1 : 0),     "int");
        // --sanitize=ownership doubles as cflat's "runtime safety checks on" mode, so core
        // libraries can gate debug-only instrumentation (array.init_capacity poison fill) on it.
        SetCompileTimeMacro("__SANITIZE_OWNERSHIP__",
            llvm::ConstantInt::get(i32, sanitizeOwnership_ ? 1 : 0), "int");

        // Command-line -D defines land last, in command-line order, so a later -D of the
        // same name wins. Reserved names were rejected in SetUserDefines, so nothing above
        // can be shadowed here.
        for (const auto& def : userDefines_)
        {
            if (!def.integerTag.empty())
            {
                // int is an i32 macro; the other tags hold their 64-bit value (a u64 as its bit pattern).
                auto* type = def.integerTag == "int" ? llvm::Type::getInt32Ty(*context)
                                                      : llvm::Type::getInt64Ty(*context);
                SetCompileTimeMacro(def.name, llvm::ConstantInt::get(type, (uint64_t)def.intValue, true), def.integerTag);
                continue;
            }
            // String define: a private constant global, same shape as __FILE__. The symbol is
            // prefixed so a define can never collide with a real global of the same name.
            const std::string symbol = "__cflat_define_" + def.name;
            auto* global = module->getOrInsertGlobal(symbol,
                llvm::ArrayType::get(llvm::Type::getInt8Ty(*context), def.stringValue.size() + 1));
            if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(global))
            {
                gv->setInitializer(llvm::ConstantDataArray::getString(*context, def.stringValue, true));
                gv->setConstant(true);
                SetCompileTimeMacro(def.name, gv, "string");
            }
        }
    }

bool LLVMBackend::IsReservedMacroName(const std::string& name)
{
        static const std::unordered_set<std::string> reserved = {
            "__PLATFORM__", "__WIN64__", "__WIN32__", "__WINDOWS__",
            "__POSIX__", "__LINUX__", "__MACOS__", "__DARWIN__",
            "__X86__", "__ARM64__", "__SANITIZE_OWNERSHIP__",
            "__FILE__", "__LINE__", "__FUNCTION__",
        };
        return reserved.count(name) != 0;
    }

// A -D value that spells an integer literal: an optional sign, decimal, 0x hex or leading-0 octal digits,
// and a suffix from the [lex.icon] set (u, l, ll, ul, lu, ull, llu; any case). Returns the macro type
// tag and the value (a u64 as its bit pattern). The rung is LLVMBackend::IntegerLiteralLadderPick's,
// the table a literal in source is typed by. False: not an integer literal, so a string macro.
static bool ParseIntegerDefineValue(const std::string& value, std::string& tag, int64_t& out)
{
        std::string_view body = value;
        const bool negative = !body.empty() && body[0] == '-';
        if (negative || (!body.empty() && body[0] == '+')) body.remove_prefix(1);
        size_t digitsEnd = body.size();
        while (digitsEnd > 0 && std::string_view("uUlL").find(body[digitsEnd - 1]) != std::string_view::npos)
            --digitsEnd;
        std::string suffix = std::string(body.substr(digitsEnd));
        for (char& c : suffix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        static const std::unordered_set<std::string> suffixes = { "", "u", "l", "ll", "ul", "lu", "ull", "llu" };
        if (!suffixes.count(suffix)) return false;
        std::string_view digits = body.substr(0, digitsEnd);
        int base = 10;
        if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'))
        {
            base = 16;
            digits.remove_prefix(2);
        }
        else if (digits.size() > 1 && digits[0] == '0') base = 8;
        uint64_t magnitude = 0;
        const char* last = digits.data() + digits.size();
        auto res = std::from_chars(digits.data(), last, magnitude, base);
        if (digits.empty() || res.ec != std::errc() || res.ptr != last) return false;
        const bool unsignedSuffix = suffix.find('u') != std::string::npos;
        const int longSuffix = static_cast<int>(std::count(suffix.begin(), suffix.end(), 'l'));
        // A negative define is unary minus on its magnitude literal, as in source: the magnitude's
        // ladder type, so -5u is u32 and -0x80000000 is unsigned int. Only an int magnitude stays "int".
        using Rung = LLVMBackend::IntegerLiteralRung;
        const Rung rung = LLVMBackend::IntegerLiteralLadderPick(magnitude, base != 10, unsignedSuffix, longSuffix);
        if (negative)
        {
            if (magnitude > static_cast<uint64_t>(INT64_MAX) + 1) return false;
            out = static_cast<int64_t>(0 - magnitude);
            tag = rung == Rung::Int ? "int" : "define:-" + std::string(body);
            return true;
        }
        out = static_cast<int64_t>(magnitude);
        // Any wider literal is re-read by the literal path (ParseNumberConstant, the scanner leaf), so its
        // codegen value and type are the literal's own (a leading '+' is dropped from the spelling).
        tag = rung == Rung::Int ? "int" : "define:" + std::string(body);
        return true;
}

bool LLVMBackend::SetUserDefines(const std::vector<std::string>& defines)
{
        userDefines_.clear();
        for (const auto& raw : defines)
        {
            auto eq = raw.find('=');
            std::string name  = (eq == std::string::npos) ? raw : raw.substr(0, eq);
            std::string value = (eq == std::string::npos) ? std::string("1") : raw.substr(eq + 1);
            if (name.empty() || (!std::isalpha((unsigned char)name[0]) && name[0] != '_'))
            {
                LogError(std::format("-D define name '{}' is not a valid identifier.", name));
                return false;
            }
            for (char c : name)
            {
                if (!std::isalnum((unsigned char)c) && c != '_')
                {
                    LogError(std::format("-D define name '{}' is not a valid identifier.", name));
                    return false;
                }
            }
            if (IsReservedMacroName(name))
            {
                LogError(std::format("-D cannot redefine the builtin compile-time macro '{}'.", name));
                return false;
            }

            UserDefine def;
            def.name = name;
            // An integer literal becomes an integer macro typed as that literal is in source; anything else
            // (including an integer literal too large for its own type) stays a string macro.
            if (!ParseIntegerDefineValue(value, def.integerTag, def.intValue))
                def.stringValue = value;
            // Later duplicates win: drop any earlier definition of the same name.
            std::erase_if(userDefines_, [&](const UserDefine& d) { return d.name == def.name; });
            userDefines_.push_back(std::move(def));
        }
        return true;
    }

LLVMBackend::CompileTimeMacro LLVMBackend::GetCompileTimeMacro(const std::string& name)
{
        auto it = compileTimeMacros.find(name);
        if (it != compileTimeMacros.end())
            return it->second;
        return {"", nullptr, ""};
    }

const LLVMBackend::StructData* LLVMBackend::FindDataStructure(const std::string& structName)
{
        EnsureCxxRecordProjected(structName, false);
        auto result = dataStructures.find(structName);
        return result != dataStructures.end() ? &result->second : nullptr;
    }

const LLVMBackend::StructData* LLVMBackend::FindDataStructure(llvm::StructType* structType)
{
        // The registry key is normally the struct's own name.
        if (structType != nullptr && structType->hasName())
            if (auto it = dataStructures.find(structType->getName().str());
                it != dataStructures.end() && it->second.StructType == structType)
                return &it->second;
        for (const auto& [_, structData] : dataStructures)
            if (structData.StructType == structType) return &structData;
        return nullptr;
    }

LLVMBackend::StructData LLVMBackend::GetDataStructure(const std::string& structName)
{
        const StructData* data = FindDataStructure(structName);
        return data != nullptr ? *data : StructData{};
    }

LLVMBackend::StructData LLVMBackend::GetDataStructure(llvm::StructType* structType)
{
        const StructData* data = FindDataStructure(structType);
        return data != nullptr ? *data : StructData{};
    }

llvm::StructType* LLVMBackend::GetDataStructureType(const std::string& structName)
{
        const StructData* data = FindDataStructure(structName);
        return data != nullptr ? data->StructType : nullptr;
    }

llvm::StructType* LLVMBackend::GetDataStructureType(llvm::StructType* structType)
{
        const StructData* data = FindDataStructure(structType);
        return data != nullptr ? data->StructType : nullptr;
    }

void LLVMBackend::ApplyAbiCallAttributes(llvm::CallBase* ci, const AbiRecipe& recipe,
                                        unsigned paramOffset, bool includeReturn)
{
        unsigned attrIdx = paramOffset;
        if (includeReturn && recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            const unsigned sretIdx = paramOffset + SRetArgIndex(recipe);
            ci->addParamAttr(sretIdx, llvm::Attribute::getWithStructRetType(*context, recipe.retSlot.structTy));
            ci->addParamAttr(sretIdx, llvm::Attribute::NoAlias);
            if (recipe.retSlot.align > 0)
                ci->addParamAttr(sretIdx, llvm::Attribute::getWithAlignment(*context, llvm::Align(recipe.retSlot.align)));
            if (SRetArgIndex(recipe) == 0) ++attrIdx;
        }
        for (size_t i = 0; i < recipe.paramSlots.size(); ++i)
        {
            const AbiSlot& s = recipe.paramSlots[i];
            if (i == 1 && SRetArgIndex(recipe) == 1) ++attrIdx;   // skip the sret slot behind `this`
            if (s.kind == AbiSlot::ByVal)
            {
                if (s.indirectByVal)
                    ci->addParamAttr(attrIdx, llvm::Attribute::getWithByValType(*context, s.structTy));
                if (s.align > 0)
                    ci->addParamAttr(attrIdx, llvm::Attribute::getWithAlignment(*context, llvm::Align(s.align)));
            }
            else if (s.kind == AbiSlot::Direct)
            {
                if (s.signExt) ci->addParamAttr(attrIdx, llvm::Attribute::SExt);
                if (s.zeroExt) ci->addParamAttr(attrIdx, llvm::Attribute::ZExt);
            }
            attrIdx += SlotLLVMParamCount(s); // CoercePair expands to two LLVM params
        }
    }

/*
 * Per-slot argument lowering shared by every ABI-lowered call: the extern/C++ symbol door
 * (EmitAbiLoweredCall) and a call through a thin function<> value (the C ABI of its signature).
 * Appends the lowered LLVM arguments for argList to loweredArgs; the sret slot is NOT added here.
 */
void LLVMBackend::LowerAbiArgs(const AbiRecipe& recipe, const std::vector<llvm::Value*>& argList,
                               const std::vector<llvm::Value*>* indirectArgAddrs,
                               const std::vector<llvm::Value*>* rawArrayCounts,
                               std::vector<llvm::Value*>& loweredArgs)
{
        for (size_t i = 0; i < argList.size() && i < recipe.paramSlots.size(); ++i)
        {
            const AbiSlot& s = recipe.paramSlots[i];
            llvm::Value* v = argList[i];
            if (s.kind == AbiSlot::Direct)
            {
                loweredArgs.push_back(v);
                if (!s.countAfter && rawArrayCounts != nullptr && i < rawArrayCounts->size()
                    && (*rawArrayCounts)[i] != nullptr)
                    loweredArgs.push_back((*rawArrayCounts)[i]);
            }
            else if (s.kind == AbiSlot::Ignore)
            {
                // Clang passes nothing for this argument.
            }
            else if (s.kind == AbiSlot::CoerceToInt)
            {
                // v is a struct value. Place in an alloca, then load the eightbyte through a
                // bitcast - portable across all element layouts and lets LLVM coalesce. The
                // coerce type may be integer or SSE (float/double/<2 x float>) under SysV.
                auto* slot = AllocaForCoerce(s.structTy, s.coerceTy, s.align, "abi.coerce");
                builder->CreateStore(v, slot);
                loweredArgs.push_back(LoadCoerceAt(slot, s.coerceTy, 0));
            }
            else if (s.kind == AbiSlot::CoerceFlat)
            {
                // Clang's general direct coercion: store the record, then hand over one argument
                // per element of the coerce struct, read at THAT struct's own field offsets.
                auto* slot = AllocaForCoerce(s.structTy, s.coerceStructTy, s.align, "abi.coerce");
                builder->CreateStore(v, slot);
                const llvm::StructLayout* sl = module->getDataLayout().getStructLayout(s.coerceStructTy);
                for (unsigned e = 0; e < s.coerceStructTy->getNumElements(); ++e)
                    loweredArgs.push_back(LoadCoerceAt(slot, s.coerceStructTy->getElementType(e),
                                                       sl->getElementOffset(e)));
            }
            else if (s.kind == AbiSlot::CoercePair)
            {
                // SysV: two eightbytes passed as two separate scalar params (eightbyte 0 at
                // byte offset 0, eightbyte 1 at byte offset 8).
                auto* slot = AllocaAtEntry(s.structTy, nullptr, "abi.coerce", s.align);
                builder->CreateStore(v, slot);
                loweredArgs.push_back(LoadCoerceAt(slot, s.coerceTy, 0));
                loweredArgs.push_back(LoadCoerceAt(slot, s.coerceTy2, 8));
            }
            else // ByVal
            {
                // A caller-prepared address (a nontrivial C++ temp that was copy- or
                // move-CONSTRUCTED) is handed over as is: storing a loaded struct over it would
                // be exactly the byte copy the C++ type forbids.
                llvm::Value* ready = indirectArgAddrs != nullptr && i < indirectArgAddrs->size()
                    ? (*indirectArgAddrs)[i] : nullptr;
                if (ready != nullptr)
                {
                    loweredArgs.push_back(ready);
                }
                else
                {
                    auto* slot = AllocaAtEntry(s.structTy, nullptr, "abi.byval", s.align);
                    builder->CreateStore(v, slot);
                    loweredArgs.push_back(slot);
                }
            }
            // The C-ABI count of a counted parameter follows its slots; a missing count is the
            // unknown-count sentinel, as at every other call that cannot derive one.
            if (s.countAfter)
            {
                llvm::Value* count = rawArrayCounts != nullptr && i < rawArrayCounts->size()
                    ? (*rawArrayCounts)[i] : nullptr;
                loweredArgs.push_back(count != nullptr ? count : builder->getInt64(-1));
            }
        }

}

/*
 * Decodes the register-returned value of an ABI-lowered call into the natural CFlat value. An sret
 * return is decoded by the caller (its slot is the result); Ignore is decided by the caller too.
 */
llvm::Value* LLVMBackend::DecodeAbiRegisterReturn(const AbiRecipe& recipe, llvm::Value* ci)
{
        // Marked so a consumer can tell the decoded result from a load of a named slot.
        auto loadResult = [&](llvm::Type* type, llvm::Value* slot)
        {
            auto* load = builder->CreateLoad(type, slot);
            load->setMetadata("cflat.abi.call.result", llvm::MDNode::get(*context, {}));
            return load;
        };
        if (recipe.retSlot.kind == AbiSlot::CoerceToInt)
        {
            auto* slot = AllocaForCoerce(recipe.retSlot.structTy, recipe.retSlot.coerceTy,
                                         recipe.retSlot.align, "abi.ret");
            StoreCoerceAt(slot, ci, 0);
            return loadResult(recipe.retSlot.structTy, slot);
        }
        if (recipe.retSlot.kind == AbiSlot::CoerceFlat)
        {
            const AbiSlot& rs = recipe.retSlot;
            auto* slot = AllocaForCoerce(rs.structTy, rs.coerceStructTy, rs.align, "abi.ret");
            const llvm::StructLayout* sl = module->getDataLayout().getStructLayout(rs.coerceStructTy);
            for (unsigned e = 0; e < rs.coerceStructTy->getNumElements(); ++e)
                StoreCoerceAt(slot, builder->CreateExtractValue(ci, e), sl->getElementOffset(e));
            return loadResult(rs.structTy, slot);
        }
        if (recipe.retSlot.kind == AbiSlot::CoercePair)
        {
            // SysV: result is a { eightbyte0, eightbyte1 } aggregate; scatter each half back
            // into the struct slot at byte offsets 0 and 8, then reload the natural struct.
            auto* slot = AllocaAtEntry(recipe.retSlot.structTy, nullptr, "abi.ret", recipe.retSlot.align);
            StoreCoerceAt(slot, builder->CreateExtractValue(ci, 0), 0);
            StoreCoerceAt(slot, builder->CreateExtractValue(ci, 1), 8);
            return loadResult(recipe.retSlot.structTy, slot);
        }
        return ci; // Direct return
}

llvm::Value* LLVMBackend::EmitAbiLoweredCall(const FunctionSymbol& candidate, std::vector<llvm::Value*>& argList,
                                            llvm::Value* sretDest,
                                            const std::vector<llvm::Value*>* indirectArgAddrs,
                                            llvm::Value* calleeOverride,
                                            const std::vector<llvm::Value*>* rawArrayCounts,
                                            bool mayUnwind,
                                            const AbiRecipe* callRecipe)
{
        const AbiRecipe& recipe = callRecipe != nullptr ? *callRecipe : candidate.Recipe;
        std::vector<llvm::Value*> loweredArgs;
        loweredArgs.reserve(argList.size() + (recipe.retSlot.kind == AbiSlot::SRetReturn ? 1 : 0));

        llvm::Value* sretSlot = nullptr;
        const bool sretIntoCallerSlot = sretDest != nullptr
            && recipe.retSlot.kind == AbiSlot::SRetReturn;
        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            sretSlot = sretIntoCallerSlot
                ? sretDest
                : AllocaAtEntry(recipe.retSlot.structTy, nullptr, "sret", recipe.retSlot.align);
            loweredArgs.push_back(sretSlot);
        }

        if (callRecipe != nullptr)
        {
            std::vector<llvm::Value*> promotedArgs = argList;
            if (candidate.Variadic)
                for (size_t t = candidate.Parameters.size(); t < promotedArgs.size(); ++t)
                    promotedArgs[t] = PromoteVariadicArgument(promotedArgs[t]);
            LowerAbiArgs(recipe, promotedArgs, indirectArgAddrs, rawArrayCounts, loweredArgs);
        }
        else
        {
            LowerAbiArgs(recipe, argList, indirectArgAddrs, rawArrayCounts, loweredArgs);
        }
        // MS ABI instance method: the hidden slot was pushed first, the ABI wants it after `this`.
        if (SRetArgIndex(recipe) == 1 && loweredArgs.size() > 1)
            std::swap(loweredArgs[0], loweredArgs[1]);
        // Without a call-site arrangement only scalar varargs can be appended to the declaration
        // recipe. Aggregate variadic tails use the full Clang call arrangement above.
        if (candidate.Variadic && callRecipe == nullptr)
            for (size_t t = recipe.paramSlots.size(); t < argList.size(); ++t)
                loweredArgs.push_back(PromoteVariadicArgument(argList[t]));

        // A CFlat callee with a result slot (a constructor, a function returning a class) returns no
        // call value, so its owned temporary arguments are ledgered here, by LLVM argument index.
        const bool cflatBody = candidate.HasCFlatDefinition() && calleeOverride == nullptr;
        if (cflatBody)
        {
            if (mayUnwind) PreserveRetainedJoinArmTempsBeforeCall(candidate.Function, loweredArgs);
            if (mayUnwind || candidate.Function->isDeclaration())
                RegisterDirectOwningPtrArgsBeforeCall(candidate.Function, loweredArgs);
        }

        // A virtual member is reached through the pointer loaded out of the receiver's vptr; the
        // SIGNATURE still comes from the declaration, which carries clang's own arrangement.
        auto* ci = CreateCallOrInvoke(candidate.Function->getFunctionType(),
            calleeOverride != nullptr ? calleeOverride : candidate.Function, loweredArgs, mayUnwind,
            "", candidate.HasCFlatDefinition());
        ci->setCallingConv(candidate.Function->getCallingConv());
        ApplyAbiCallAttributes(ci, recipe);
        // The returned value is reloaded from a register-return temp, which hides this call from the
        // ownership gates at the caller: gate retained join-arm temps on the call itself.
        DropRetainedJoinArmPtrTemps(ci);
        if (cflatBody) RegisterNonEscapingOwningPtrArgs(ci);
        if (candidate.Function->hasRetAttribute(llvm::Attribute::SExt))
            ci->addRetAttr(llvm::Attribute::SExt);
        if (candidate.Function->hasRetAttribute(llvm::Attribute::ZExt))
            ci->addRetAttr(llvm::Attribute::ZExt);

        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            // Constructed straight into the caller's storage: the slot IS the result.
            if (sretIntoCallerSlot) return sretSlot;
            return builder->CreateLoad(recipe.retSlot.structTy, sretSlot);
        }
        if (recipe.retSlot.kind == AbiSlot::Ignore)
            return llvm::Constant::getNullValue(GetCCompatibleType(candidate.ReturnType));
        return DecodeAbiRegisterReturn(recipe, ci);
    }

/*
 * Scratch slot for a coercion. Clang may coerce a record to a type WIDER than the record itself
 * (a 12-byte aggregate to [2 x i64] on AArch64), so a plain alloca of the record would be read
 * past its end. Allocate whichever of the two is larger, and at the stricter alignment.
 */
llvm::AllocaInst* LLVMBackend::AllocaForCoerce(llvm::Type* structTy, llvm::Type* coerceTy,
                                               uint64_t align, const char* name)
{
        const llvm::DataLayout& dl = module->getDataLayout();
        llvm::Type* holder = structTy;
        if (coerceTy != nullptr
            && (uint64_t)dl.getTypeAllocSize(coerceTy) > (uint64_t)dl.getTypeAllocSize(structTy))
            holder = coerceTy;
        uint64_t want = std::max<uint64_t>(align, dl.getABITypeAlign(structTy).value());
        if (coerceTy != nullptr) want = std::max<uint64_t>(want, dl.getABITypeAlign(coerceTy).value());
        return AllocaAtEntry(holder, nullptr, name, want);
    }

llvm::Value* LLVMBackend::LoadCoerceAt(llvm::Value* structSlot, llvm::Type* coerceTy, uint64_t byteOff)
{
        llvm::Value* p = structSlot;
        if (byteOff != 0)
        {
            auto* i8p = builder->CreateBitCast(structSlot, cflat_llvm::PointerTo(builder->getInt8Ty()));
            p = builder->CreateInBoundsGEP(builder->getInt8Ty(), i8p, builder->getInt64(byteOff));
        }
        auto* cp = builder->CreateBitCast(p, cflat_llvm::PointerTo(coerceTy));
        return builder->CreateLoad(coerceTy, cp);
    }

void LLVMBackend::StoreCoerceAt(llvm::Value* structSlot, llvm::Value* val, uint64_t byteOff)
{
        llvm::Value* p = structSlot;
        if (byteOff != 0)
        {
            auto* i8p = builder->CreateBitCast(structSlot, cflat_llvm::PointerTo(builder->getInt8Ty()));
            p = builder->CreateInBoundsGEP(builder->getInt8Ty(), i8p, builder->getInt64(byteOff));
        }
        auto* cp = builder->CreateBitCast(p, cflat_llvm::PointerTo(val->getType()));
        builder->CreateStore(val, cp);
    }

/*
 * C default argument promotions for one variadic argument: i1 zero-extends, 8/16-bit ints
 * sign-extend to i32, float and half widen to double. Every variadic tail goes through here,
 * the plain call path and the ABI-lowered (sret) path alike.
 */
std::string LLVMBackend::AggregateVariadicArgumentType(const NamedVariable& arg) const
{
        if (arg.TypeAndValue.Pointer) return "";
        if (arg.Primary != nullptr
            && arg.Primary->getType() == llvm::StructType::getTypeByName(*context, "string"))
            return "";
        std::string name = arg.TypeAndValue.TypeName;
        if (name.empty())
            if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
                    arg.Primary != nullptr ? arg.Primary->getType() : arg.BaseType))
                name = st->getName().str();
        if (name.empty()) return "";
        if (IsDataStructure(name)
            || (arg.Primary != nullptr && arg.Primary->getType()->isStructTy()))
            return name;
        return "";
}

llvm::Value* LLVMBackend::PromoteVariadicArgument(llvm::Value* value)
{
        auto valueType = value->getType();
        // bool (i1) is zero-extended: sign-extending it would pass true as -1.
        if (valueType->isIntegerTy(1))
            return builder->CreateZExt(value, builder->getInt32Ty(), "conv");
        if (valueType->isIntegerTy(8) || valueType->isIntegerTy(16))
            return builder->CreateSExt(value, builder->getInt32Ty(), "conv");
        if (valueType->is16bitFPTy() || valueType->isFloatTy())
            return builder->CreateFPExt(value, builder->getDoubleTy(), "conv");
        if (valueType->isVectorTy())
        {
            // A simd vector has no default argument promotion, so printf would read
            // whatever the ABI put in the first slot - 1065353216 for a 1.0f splat.
            auto* fv = llvm::dyn_cast<llvm::FixedVectorType>(valueType);
            LogError(std::format(
                "cannot pass simd vector storage with {} lanes to a variadic function - "
                "pass one lane with 'v[i]', or reduce it with 'simd<T,N>.reduce_add(v)'.",
                fv != nullptr ? (uint64_t)fv->getNumElements() : (uint64_t)0));
        }
        return value;
}

llvm::Value* LLVMBackend::CreateFunctionCall(llvm::Function* func, const std::vector<llvm::Value*>& arg,
                                            bool mayUnwind,
                                            bool calleeHasCFlatDefinition)
{
        // Perform Default Argument Promotions for Variadic arguments
        std::vector<llvm::Value*> callArgs;
        if (func->isVarArg())
        {
            size_t varArgStart = func->arg_size();
            for (auto value : arg)
            {
                if (varArgStart > 0)
                {
                    auto destArgument = func->getArg(static_cast<unsigned int>(func->arg_size() - varArgStart));
                    callArgs.push_back(Upconvert(value, destArgument));
                    varArgStart--;
                    continue;
                }
                callArgs.push_back(PromoteVariadicArgument(value));
            }
        }
        else
        {
            for (int i = 0; i < (int)arg.size(); i++)
                callArgs.push_back(Upconvert(arg[i], func->getArg(i)));
        }

        auto* ci = CreateCallOrInvoke(func->getFunctionType(), func, callArgs, mayUnwind, "",
                                      calleeHasCFlatDefinition);
        ci->setCallingConv(func->getCallingConv());
        if (func->hasRetAttribute(llvm::Attribute::SExt))
            ci->addRetAttr(llvm::Attribute::SExt);
        if (func->hasRetAttribute(llvm::Attribute::ZExt))
            ci->addRetAttr(llvm::Attribute::ZExt);
        return ci;
    }

bool LLVMBackend::IsOwningValue(llvm::Value* value) const
{
        if (!value) return false;
        auto* loadInst = llvm::dyn_cast<llvm::LoadInst>(value);
        if (!loadInst) return false;
        auto* srcAlloca = loadInst->getPointerOperand();
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [varName, nv] : frame.namedVariable)
                if (nv.Storage == srcAlloca && nv.IsOwning) return true;
            for (const auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == srcAlloca && nv.IsOwning) return true;
        }
        return false;
    }

// Oldest declaration first: a binding's BindOrder is fixed at scope entry, and 0 (unset) sorts last.
static uint64_t BindOrderKey(const LLVMBackend::NamedVariable& nv)
{
        return nv.BindOrder != 0 ? nv.BindOrder : ~uint64_t{0};
    }

const LLVMBackend::NamedVariable* LLVMBackend::FindVariableByStorage(const llvm::Value* slot) const
{
        // Every frame is scanned: an alias local and its owner share the slot, and the owner is the oldest.
        if (slot == nullptr) return nullptr;
        const NamedVariable* found = nullptr;
        auto consider = [&](const NamedVariable& nv) {
            if (nv.Storage == slot && (found == nullptr || BindOrderKey(nv) < BindOrderKey(*found)))
                found = &nv;
        };
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [varName, nv] : frame.namedVariable) consider(nv);
            for (const auto& [varName, nv] : frame.functionArgument) consider(nv);
        }
        return found;
    }

std::vector<const LLVMBackend::NamedVariable*> LLVMBackend::VariablesByStorage(const llvm::Value* slot) const
{
        // Kept in declaration order as they are met (a slot has one or two bindings in practice).
        std::vector<const NamedVariable*> found;
        if (slot == nullptr) return found;
        auto add = [&](const NamedVariable& nv) {
            if (nv.Storage != slot) return;
            auto pos = found.end();
            while (pos != found.begin() && BindOrderKey(**(pos - 1)) > BindOrderKey(nv)) --pos;
            found.insert(pos, &nv);
        };
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [varName, nv] : frame.namedVariable) add(nv);
            for (const auto& [varName, nv] : frame.functionArgument) add(nv);
        }
        return found;
    }

bool LLVMBackend::IsNativeConstObject(const TypeAndValue& tv) const
{
        return tv.IsConstObject() && !IsCxxRecord(tv.TypeName);
    }

bool LLVMBackend::IsCHeaderStaticGlobal(const llvm::Value* storage) const
{
        auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage);
        return global != nullptr && global->getMetadata("cflat.c-header-static") != nullptr;
    }

bool LLVMBackend::IsNativeConstGlobal(const NamedVariable& globalNV) const
{
        auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(globalNV.Storage);
        if (global == nullptr || !IsNativeConstObject(globalNV.TypeAndValue)) return false;
        const std::string symbol = global->getName().str();
        return cGlobalSymbols_.count(symbol) == 0 && cxxHeaderGlobalSymbols_.count(symbol) == 0;
    }

std::optional<LLVMBackend::ConstObjectRoot> LLVMBackend::FindConstObjectRoot(
    const llvm::Value* address) const
{
        if (address == nullptr) return std::nullopt;
        /*
         * One walk of the scopes answers three ordered scans at once (a long body holds thousands
         * of bindings, so a walk per scan dominated). In priority order:
         *  1. A binding whose storage IS the address or a GEP base of it, nearest step first: a
         *     range-for element borrow, or a lambda's by-value env slot (a GEP off the env).
         *  2. Alloca / argument root: a binding or parameter stored there.
         *  3. Load root: a lambda's by-reference capture of a const object, whose storage
         *     (struct) or decayed element pointer (array) is the address loaded from the env.
         * Each scan keeps its first match in scope order (innermost frame, locals before args).
         */
        llvm::SmallVector<const llvm::Value*, 4> steps;
        for (const llvm::Value* step = address; step != nullptr;)
        {
            steps.push_back(step);
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(step)) step = gep->getPointerOperand();
            else step = nullptr;
        }
        const llvm::Value* root = llvm::getUnderlyingObject(address, 0);
        const bool slotRoot = llvm::isa<llvm::AllocaInst>(root) || llvm::isa<llvm::Argument>(root);
        const bool loadRoot = llvm::isa<llvm::LoadInst>(root);
        size_t bestStep = steps.size();
        std::optional<ConstObjectRoot> stepHit, slotHit, loadHit;
        for (auto frame = stackNamedVariable.rbegin(); frame != stackNamedVariable.rend(); ++frame)
        {
            for (const auto& [varName, nv] : frame->namedVariable)
            {
                for (size_t k = 0; k < bestStep; ++k)
                    if (nv.Storage == steps[k] && nv.TypeAndValue.IsConstObject())
                    {
                        bestStep = k;
                        stepHit = ConstObjectRoot{ varName, nv.Storage, nv.BaseType };
                        break;
                    }
                if (bestStep == 0) return stepHit;
                if (slotRoot && !slotHit && nv.Storage == root && nv.TypeAndValue.IsConstObject())
                    slotHit = ConstObjectRoot{ varName, nv.Storage, nv.BaseType };
                if (loadRoot && !loadHit && nv.IsClosureRefCapture && nv.TypeAndValue.IsConstObject()
                    && (nv.Storage == root || (nv.Storage == nullptr && nv.Primary == root)))
                    loadHit = ConstObjectRoot{ varName, const_cast<llvm::Value*>(root), nv.BaseType };
            }
            if (slotRoot && !slotHit)
                for (const auto& [varName, nv] : frame->functionArgument)
                    if (nv.Storage == root && nv.TypeAndValue.IsConstObject())
                    {
                        slotHit = ConstObjectRoot{ varName, nv.Storage, nv.BaseType };
                        break;
                    }
        }
        if (stepHit) return stepHit;
        if (slotRoot) return slotHit;
        if (loadRoot) return loadHit;
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(root);
        if (global == nullptr) return std::nullopt;
        const std::string symbol = global->getName().str();
        if (cGlobalSymbols_.count(symbol) != 0 || cxxHeaderGlobalSymbols_.count(symbol) != 0)
            return std::nullopt;
        // The symbol name is the usual key; scan only when a namespaced key spells it differently.
        if (auto direct = globalNamedVariable.find(symbol);
            direct != globalNamedVariable.end() && direct->second == global)
        {
            auto tv = globalVariableTypes.find(symbol);
            if (tv != globalVariableTypes.end() && tv->second.IsConstObject())
                return ConstObjectRoot{ symbol, direct->second, global->getValueType() };
            return std::nullopt;
        }
        for (const auto& [varName, slot] : globalNamedVariable)
        {
            if (slot != global) continue;
            auto tv = globalVariableTypes.find(varName);
            if (tv != globalVariableTypes.end() && tv->second.IsConstObject())
                return ConstObjectRoot{ varName, slot, slot->getValueType() };
        }
        return std::nullopt;
    }

namespace
{
    // The pointee level of a pointer (or view) slot is one bit below the object bit.
    bool ConstSlotPointeeIsConst(const LLVMBackend::TypeAndValue& tv)
    {
        const int depth = tv.ValuePointerDepth();
        return depth >= 1 && ((tv.ConstMask >> (depth - 1)) & 1u) != 0;
    }
}

/*
 * The declared type of the slot a pointer was loaded from: a live binding, a native or C header
 * global, a native struct field (through any array steps), or an element of an array binding.
 * Null when the slot is anything else (pointer arithmetic, a temporary).
 */
const LLVMBackend::TypeAndValue* LLVMBackend::DeclaredConstSlot(const llvm::Value* slot,
    std::string& name, int depth) const
{
        if (slot == nullptr || depth > 8) return nullptr;
        if (const auto* nv = FindVariableByStorage(slot))
        {
            name = nv->TypeAndValue.VariableName;
            return &nv->TypeAndValue;
        }
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(slot))
        {
            // A C or C++ header global spells its levels in ConstMask.
            for (const auto& [varName, storage] : globalNamedVariable)
            {
                if (storage != global) continue;
                auto tv = globalVariableTypes.find(varName);
                if (tv == globalVariableTypes.end()) return nullptr;
                name = varName;
                return &tv->second;
            }
            return nullptr;
        }
        auto* gep = llvm::dyn_cast<llvm::GEPOperator>(slot);
        if (gep == nullptr || gep->getNumIndices() < 2) return nullptr;
        const LLVMBackend::TypeAndValue* field = nullptr;
        bool firstIndex = true;
        for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
        {
            auto* index = llvm::dyn_cast<llvm::ConstantInt>(it.getOperand());
            if (firstIndex)
            {
                firstIndex = false;
                if (index == nullptr || !index->isZero()) return nullptr;
                continue;
            }
            auto* structType = it.getStructTypeOrNull();
            if (structType == nullptr) continue;     // a fixed-array element keeps the declaration
            if (index == nullptr) return nullptr;
            if (!structType->hasName())
            {
                // A view's fat {ptr, len} slot: the view binding's own declaration.
                std::string baseName;
                const auto* base = DeclaredConstSlot(gep->getPointerOperand(), baseName, depth + 1);
                if (field != nullptr || base == nullptr || !base->IsArrayView) return nullptr;
                name = baseName;
                return base;
            }
            field = FindDeclaredFieldOfStructType(structType, index->getZExtValue());
            if (field == nullptr) return nullptr;
            name = field->VariableName;
        }
        if (field != nullptr) return field;
        return DeclaredConstSlot(gep->getPointerOperand(), name, depth + 1);
}

LLVMBackend::ConstWriteCause LLVMBackend::FindConstWriteCause(const llvm::Value* address) const
{
        ConstAnalysisScope queryScope(this);
        auto& query = queryScope.Query();
        if (address == nullptr) return {};
        auto [slot, inserted] = query.Causes.try_emplace(address);
        if (!inserted) return slot->second ? *slot->second : ConstWriteCause{};
        // A reference, not the iterator: the walk below may rehash the table.
        std::optional<ConstWriteCause>& result = slot->second;
        ConstWriteCause shallowField;   // innermost C / C++ const field on the chain (shallow)
        auto compute = [&]() -> ConstWriteCause {
        ConstWriteCause cause;
        // A C++ mutable member is writable inside a const object.
        if (IsCxxMutableFieldAccess(const_cast<llvm::Value*>(address))) return cause;
        // Const native fields on the GEP chain, innermost first. The running constructor's own
        // fields (first struct step off its `this`) are still being built.
        const llvm::Value* base = address;
        bool fieldStep = false;     // the address is a field (of a field ...) of what `base` holds
        const llvm::GEPOperator* ownerGep = nullptr;   // the step taken directly off `base`
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
        {
            ownerGep = gep;
            const bool ownThis = IsConstructingStorage(gep->getPointerOperand());
            const TypeAndValue* constField = nullptr;
            bool cxxField = false;
            bool cxxOwner = false;
            bool cOwner = false;    // a C header record: its const field is shallow too
            if (const llvm::MDNode* md = llvm::isa<llvm::Instruction>(gep)
                    ? llvm::cast<llvm::Instruction>(gep)->getMetadata("cflat.cxx.field") : nullptr)
            {
                // Offset-layout field address: one field, named by the metadata.
                fieldStep = true;
                auto* owner = md->getNumOperands() == 2 ? llvm::dyn_cast<llvm::MDString>(md->getOperand(0)) : nullptr;
                const TypeAndValue* field = FindDeclaredFieldTypeAndValueForStorage(gep);
                if (owner != nullptr && field != nullptr && field->IsConstObject() && !ownThis)
                {
                    constField = field;
                    cxxOwner = IsCxxRecord(owner->getString().str());
                    cxxField = cxxOwner && IsCxxRecord(field->TypeName);
                    cOwner = IsCRecord(owner->getString().str());
                }
            }
            else
            {
                bool firstStruct = true;
                for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
                {
                    auto* structType = it.getStructTypeOrNull();
                    if (structType == nullptr) continue;
                    fieldStep = true;
                    const bool exempt = ownThis && firstStruct;
                    firstStruct = false;
                    auto* index = llvm::dyn_cast<llvm::ConstantInt>(it.getOperand());
                    if (index == nullptr || !structType->hasName()) continue;
                    const TypeAndValue* field = FindDeclaredFieldOfStructType(structType, index->getZExtValue());
                    if (field != nullptr && field->IsConstObject() && !exempt)
                    {
                        constField = field;
                        cxxOwner = IsCxxRecord(structType->getName().str());
                        cxxField = cxxOwner && IsCxxRecord(field->TypeName);
                        cOwner = IsCRecord(structType->getName().str());
                    }
                }
            }
            if (constField != nullptr)
            {
                cause.Kind = ConstWriteCause::CauseKind::Field;
                cause.Name = constField->VariableName;
                cause.CxxObject = cxxField;
                cause.CxxShallow = cxxOwner || cOwner;
                if (!cause.CxxShallow) return cause;
                // A shallow (C / C++) const field does not end the walk: native const above it still
                // protects the field and what it reaches (`(const H)* c; *c->s->p`).
                if (shallowField.Kind == ConstWriteCause::CauseKind::None) shallowField = cause;
                cause = {};
            }
            base = gep->getPointerOperand();
        }
        if (auto root = FindConstObjectRoot(address))
        {
            cause.Kind = ConstWriteCause::CauseKind::Object;
            cause.Root = *root;
            llvm::Type* objectType = root->Type;
            while (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(objectType))
                objectType = array->getElementType();
            auto* structType = llvm::dyn_cast_or_null<llvm::StructType>(objectType);
            cause.CxxObject = structType != nullptr && structType->hasName()
                && IsCxxRecord(structType->getName().str());
            cause.CxxShallow = cause.CxxObject;
            return cause;
        }
        // An explicit cast decides the qualification of everything behind it (R7 A).
        std::string pointerName;
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(base);
            inst != nullptr && inst->getMetadata("cflat.const.cast") != nullptr)
        {
            if ((ValueConstLevels(base, pointerName) & 1u) == 0) return cause;
            cause.Kind = ConstWriteCause::CauseKind::ThroughPointer;
            cause.Name = pointerName;
            return cause;
        }
        /*
         * A pointer value P. Refused on a field path off it (`ps->n`, `get()->n`, `(c ? p : q)->n`)
         * when P's type has a const pointee, when P was read out of a slot lying strictly inside
         * const storage (transitive const: `*s.p`), or (bare `*p`, `p[i]`, `**pp`) when the
         * pointee level P reaches is const.
         */
        // A pointer a C++ declaration produced (a C++ field's value, a C++ call result): C++ const.
        const auto cxxPointer = [&]() {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(base))
                if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand()))
                {
                    if (const llvm::MDNode* md = gep->getMetadata("cflat.cxx.field"))
                        if (md->getNumOperands() == 2)
                            if (auto* owner = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                                return IsCxxRecord(owner->getString().str());
                    auto* type = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
                    return type != nullptr && type->hasName() && IsCxxRecord(type->getName().str());
                }
            return false;
        };
        // A field path into a C++ object behind P: C++ const is shallow whatever produced P.
        const auto cxxOwner = [&]() {
            if (ownerGep == nullptr) return false;
            if (auto* inst = llvm::dyn_cast<llvm::Instruction>(ownerGep))
                if (const llvm::MDNode* md = inst->getMetadata("cflat.cxx.field"))
                    if (md->getNumOperands() == 2)
                        if (auto* owner = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                            return IsCxxRecord(owner->getString().str());
            llvm::Type* type = ownerGep->getSourceElementType();
            while (auto* array = llvm::dyn_cast<llvm::ArrayType>(type)) type = array->getElementType();
            auto* structType = llvm::dyn_cast<llvm::StructType>(type);
            return structType != nullptr && structType->hasName() && IsCxxRecord(structType->getName().str());
        };
        if (fieldStep && PointerValuePointeeConst(base, pointerName))
        {
            cause.Kind = ConstWriteCause::CauseKind::ThroughPointer;
            cause.Name = pointerName;
            cause.CxxShallow = cxxPointer() || cxxOwner();
            return cause;
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(base))
        {
            const llvm::Value* slot = load->getPointerOperand();
            ConstWriteCause holder = FindConstWriteCause(slot);
            // A const slot reached through P's holder pointer protects P's pointee only if its
            // levels say so (`R* const*` keeps **P writable; native const fills every level).
            std::string holderName;
            if (holder.Kind == ConstWriteCause::CauseKind::ThroughPointer
                && ((StoredConstLevels(slot, holderName) >> 1) & 1u) == 0)
                holder.Kind = ConstWriteCause::CauseKind::None;
            if (holder.Kind != ConstWriteCause::CauseKind::None && !holder.CxxShallow
                && !(holder.Kind == ConstWriteCause::CauseKind::Object && holder.Root.Storage == slot))
                return holder;
        }
        if (!fieldStep && PointerValuePointeeConst(base, pointerName))
        {
            cause.Kind = ConstWriteCause::CauseKind::ThroughPointer;
            cause.Name = pointerName;
            cause.CxxShallow = cxxPointer();
        }
        return cause;
        };
        ConstWriteCause cause = compute();
        // Nothing above it: the shallow field's own storage stays read-only (`gcs2.p = nullptr`).
        if (cause.Kind == ConstWriteCause::CauseKind::None) cause = shallowField;
        result = cause;
        return cause;
}

namespace
{
    // Top-relative const levels of a declared type: bit 0 = the declared object, bit k = the
    // k-th level reached through it. Spelled masks are downward closed, so a set bit fills deeper.
    uint32_t DeclaredTopLevels(const LLVMBackend::TypeAndValue& tv)
    {
        uint32_t levels = 0;
        const int depth = tv.ValuePointerDepth();
        for (int j = 0; j < 32 && j <= depth; ++j)
        {
            const int bit = depth - j;
            if (bit < 32 && ((tv.ConstMask >> bit) & 1u) != 0)
                levels |= uint32_t{ 1 } << j;
        }
        // A mask that is not downward closed is a C/C++ spelling (`R* const*`): shallow, exact.
        const uint32_t spelled = tv.ConstMask & LLVMBackend::TypeAndValue::ConstBitsThrough(depth);
        if ((spelled & (spelled + 1u)) != 0) return levels;
        for (int j = 0; j < 32; ++j)
            if (((levels >> j) & 1u) != 0) return ~uint32_t{ 0 } << j;
        return 0;
    }

    // C/C++ (shallow) const: exactly the levels spelled, never filled (`int* const` leaves *p writable).
    uint32_t ExactTopLevels(const LLVMBackend::TypeAndValue& tv)
    {
        uint32_t levels = 0;
        const int depth = tv.ValuePointerDepth();
        for (int j = 0; j < 32 && j <= depth; ++j)
        {
            const int bit = depth - j;
            if (bit < 32 && ((tv.ConstMask >> bit) & 1u) != 0)
                levels |= uint32_t{ 1 } << j;
        }
        return levels;
    }

    uint32_t LevelsBelow(uint32_t levels)
    {
        return (levels >> 1) | (levels & 0x80000000u);
    }
}

uint32_t LLVMBackend::DeclaredPointeeConstLevels(const TypeAndValue& tv) const
{
        return LevelsBelow(DeclaredTopLevels(tv));
}

// Whether a string literal (or a join arm that is one) names another element type than the
// one-level pointer target: a type mismatch, reported by the type check rather than as #5-#7.
bool LLVMBackend::LiteralMismatchesPointee(const llvm::Value* value, const TypeAndValue& source,
    const TypeAndValue& target, int depth, int guard) const
{
        if (value == nullptr || guard > 8) return false;
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return LiteralMismatchesPointee(select->getTrueValue(), source, target, depth, guard + 1)
                || LiteralMismatchesPointee(select->getFalseValue(), source, target, depth, guard + 1);
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (const llvm::Value* arm : phi->incoming_values())
                if (LiteralMismatchesPointee(arm, source, target, depth, guard + 1)) return true;
            return false;
        }
        if (!IsStringLiteralGlobal(value)) return false;
        const std::string targetName = CanonicalPrimitiveTypeName(ResolveTypeAlias(target.TypeName));
        if (depth != 1) return true;
        if (targetName == "void") return false;
        // A prefixed literal's own type names it (`u8"x"` is c8, same width as char); otherwise
        // compare the element type (a join arm or a defaulted argument carries no literal type).
        if (guard == 0 && source.Pointer)
        {
            const std::string sourceName = CanonicalPrimitiveTypeName(ResolveTypeAlias(source.TypeName));
            if (sourceName == "c8" || sourceName == "c16" || sourceName == "c32" || sourceName == "wchar")
                return sourceName != targetName;
        }
        const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
        const auto* array = global != nullptr ? llvm::dyn_cast<llvm::ArrayType>(global->getValueType()) : nullptr;
        if (array == nullptr) return true;
        TypeAndValue pointee = target;
        pointee.Pointer = false;
        pointee.ElemPointer = false;
        pointee.PointerDepth = 0;
        pointee.IsArrayView = false;
        pointee.ConstMask = 0;
        return GetType(pointee) != array->getElementType();
}

bool LLVMBackend::IsStringLiteralGlobal(const llvm::Value* value) const
{
        // Constant expressions only: a cast instruction (`(char*)"x"`) carries its own levels.
        return value != nullptr && !llvm::isa<llvm::Instruction>(value)
            && stringLiteralGlobals_.count(value->stripPointerCasts()) != 0;
}

/*
 * Const levels of the object stored at `address` (bit 0) and of what its value reaches (bit k):
 * a const write cause on the address makes everything behind it const (transitive, R11);
 * otherwise a declared slot gives its spelled levels, and a computed address its value's.
 */
uint32_t LLVMBackend::StoredConstLevels(const llvm::Value* address, std::string& name, int depth) const
{
        ConstAnalysisScope queryScope(this);
        auto& query = queryScope.Query();
        if (address == nullptr || depth > kConstAnalysisMaxDepth) return 0;
        auto [slot, inserted] = query.Levels.try_emplace(ConstLevelKey{ address, depth, true, name });
        if (!inserted)
        {
            if (!slot->second) return 0;
            name = slot->second->Name;
            return slot->second->Levels;
        }
        // A reference, not the iterator: the walk below may rehash the table.
        std::optional<ConstLevelResult>& result = slot->second;
        auto compute = [&]() -> uint32_t {
        if (IsStringLiteralGlobal(address)) return ValueConstLevels(address, name, depth + 1);
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(address);
            inst != nullptr && inst->getMetadata("cflat.const.cast") != nullptr)
            return ValueConstLevels(address, name, depth + 1);
        if (auto cause = FindConstWriteCause(address); cause.Kind != ConstWriteCause::CauseKind::None)
        {
            name = cause.Kind == ConstWriteCause::CauseKind::Object ? cause.Root.Name : cause.Name;
            // `*P` or `P[i]` (no field step): exactly P's own levels, so `R* const*` leaves **P writable.
            bool fieldPath = false;
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address))
                for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
                    fieldPath = fieldPath || it.getStructTypeOrNull() != nullptr;
            if (!cause.CxxShallow && cause.Kind == ConstWriteCause::CauseKind::ThroughPointer && !fieldPath)
                return ValueConstLevels(address, name, depth + 1);
            if (!cause.CxxShallow) return ~uint32_t{ 0 };
            // Shallow C++ const: the slot itself, and what its own declaration spells below it.
            std::string slotName;
            const auto* tv = DeclaredConstSlot(address, slotName);
            return 1u | (tv != nullptr ? ExactTopLevels(*tv) : 0u);
        }
        // Storage inside a const C/C++ header global (the object, an element or a field): shallow const.
        if (llvm::isa<llvm::GlobalVariable>(address) || llvm::isa<llvm::GEPOperator>(address))
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(address));
                IsConstHeaderGlobal(global) && !IsCxxMutableFieldAccess(const_cast<llvm::Value*>(address)))
            {
                name = global->getName().str();
                if (auto* shadow = CxxFoldedJoinShadow(global); shadow != nullptr && shadow != global)
                    name = shadow->getName().str();
                std::string slotName;
                const auto* tv = DeclaredConstSlot(address, slotName);
                return 1u | (tv != nullptr ? ExactTopLevels(*tv) : 0u);
            }
        if (llvm::isa<llvm::AllocaInst>(address) || llvm::isa<llvm::GlobalVariable>(address)
            || llvm::isa<llvm::GEPOperator>(address))
        {
            std::string slotName;
            if (const auto* tv = DeclaredConstSlot(address, slotName))
            {
                name = slotName;
                return DeclaredTopLevels(*tv);
            }
            // An unnamed spill slot (a parenthesized pointer expression): what was stored in it.
            if (auto* spill = llvm::dyn_cast<llvm::AllocaInst>(address))
            {
                const llvm::StoreInst* only = nullptr;
                for (const llvm::User* user : spill->users())
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == spill)
                    {
                        if (only != nullptr) return 0;
                        only = store;
                    }
                if (only == nullptr || !only->getValueOperand()->getType()->isPointerTy()) return 0;
                return StoredConstLevels(only->getValueOperand(), name, depth + 1) << 1;
            }
            if (!llvm::isa<llvm::GEPOperator>(address)) return 0;
        }
        return ValueConstLevels(address, name, depth + 1);
        };
        const uint32_t levels = compute();
        result = ConstLevelResult{ levels, name };
        return levels;
}

/*
 * Const levels behind pointer value `pointer` (bit 0 = `*pointer`, bit 1 = `**pointer`), from the
 * expression that produced it: an explicit cast or member-access receiver stamp, the slot it was
 * loaded from, a call's return type, pointer arithmetic over a pointer, or any arm of a join.
 */
uint32_t LLVMBackend::ValueConstLevels(const llvm::Value* pointer, std::string& name, int depth) const
{
        ConstAnalysisScope queryScope(this);
        auto& query = queryScope.Query();
        if (pointer == nullptr || depth > kConstAnalysisMaxDepth) return 0;
        auto [slot, inserted] = query.Levels.try_emplace(ConstLevelKey{ pointer, depth, false, name });
        if (!inserted)
        {
            if (!slot->second) return 0;
            name = slot->second->Name;
            return slot->second->Levels;
        }
        // A reference, not the iterator: the walk below may rehash the table.
        std::optional<ConstLevelResult>& result = slot->second;
        auto compute = [&]() -> uint32_t {
        // A string literal is a `(const char)*` (R11): its characters are read-only.
        if (IsStringLiteralGlobal(pointer))
        {
            name = "string literal";
            return ~uint32_t{ 0 };
        }
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(pointer))
        {
            if (const llvm::MDNode* md = inst->getMetadata("cflat.const.cast"))
            {
                uint32_t levels = 0;
                if (md->getNumOperands() == 2)
                {
                    if (auto* text = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                        name = text->getString().str();
                    if (auto* c = llvm::mdconst::dyn_extract<llvm::ConstantInt>(md->getOperand(1)))
                        levels = static_cast<uint32_t>(c->getZExtValue());
                }
                return levels;
            }
            if (inst->getMetadata("cflat.pointee.mutable") != nullptr) return 0;
            if (const llvm::MDNode* md = inst->getMetadata("cflat.pointee.const"))
            {
                if (md->getNumOperands() == 1)
                    if (auto* text = llvm::dyn_cast<llvm::MDString>(md->getOperand(0)))
                        name = text->getString().str();
                return ~uint32_t{ 0 };
            }
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(pointer))
            return LevelsBelow(StoredConstLevels(load->getPointerOperand(), name, depth + 1));
        if (auto* call = llvm::dyn_cast<llvm::CallInst>(pointer))
        {
            const auto* symbol = FindSymbolForFunction(call->getCalledFunction());
            if (symbol == nullptr) return 0;
            const uint32_t levels = DeclaredPointeeConstLevels(symbol->ReturnType);
            if (levels == 0) return 0;
            name = call->getCalledFunction()->getName().str();
            if (std::string spelled = SpellFunctionSymbol(*this, name); !spelled.empty()) name = spelled;
            // A C++ function's IR name is mangled (Itanium "_Z", Microsoft "?"): name it by its
            // CFlat table key.
            if (const llvm::StringRef irName = call->getCalledFunction()->getName();
                irName.starts_with("_Z") || irName.starts_with("?"))
                for (const auto& [key, overloads] : functionTable)
                    for (const auto& candidate : overloads)
                        if (&candidate == symbol) name = key + "()";
            return levels;
        }
        // A join is const where either arm is (C++: the composite pointer type).
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(pointer))
        {
            uint32_t levels = 0;
            for (const llvm::Value* arm : phi->incoming_values())
            {
                std::string armName;
                const uint32_t armLevels = StoredConstLevels(arm, armName, depth + 1);
                if (armLevels != 0 && levels == 0) name = armName;
                levels |= armLevels;
            }
            return levels;
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(pointer))
        {
            std::string trueName, falseName;
            const uint32_t t = StoredConstLevels(select->getTrueValue(), trueName, depth + 1);
            const uint32_t f = StoredConstLevels(select->getFalseValue(), falseName, depth + 1);
            name = t != 0 ? trueName : falseName;
            return t | f;
        }
        // Pointer arithmetic and element addressing over a pointer keep its qualification.
        if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(pointer))
        {
            for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
                if (it.getStructTypeOrNull() != nullptr) return 0;
            return StoredConstLevels(gep->getPointerOperand(), name, depth + 1);
        }
        return 0;
        };
        const uint32_t levels = compute();
        result = ConstLevelResult{ levels, name };
        return levels;
}

bool LLVMBackend::PointerValuePointeeConst(const llvm::Value* pointer, std::string& name, int depth) const
{
        return (ValueConstLevels(pointer, name, depth) & 1u) != 0;
}

/*
 * C++ [conv.qual] over pointee levels 0..depth-1 (top-relative): a level const in the source
 * must be const in the target, and a target that adds const below the first level needs every
 * level above it const too (`int** -> (const int)**` is refused, `-> (const int*)*` is not).
 */
bool LLVMBackend::QualificationDiscardsConst(uint32_t source, uint32_t target, int depth)
{
        for (int j = 0; j < depth; ++j)
        {
            const bool s = ((source >> j) & 1u) != 0;
            const bool t = ((target >> j) & 1u) != 0;
            if (s && !t) return true;
            if (t && !s)
                for (int k = 0; k < j; ++k)
                    if (((target >> k) & 1u) == 0) return true;
        }
        return false;
}

/*
 * The pointee depth an implicit conversion of `value` to `target` checks for const (#5-#7), or 0
 * when the conversion is not a const-checked pointer conversion. Shared by the typed check and
 * the `auto` deduction so both decide the same cells.
 */
int LLVMBackend::ConstCheckedConversionDepth(const llvm::Value* value, const TypeAndValue& source,
    const TypeAndValue& target) const
{
        if (value == nullptr || !value->getType()->isPointerTy()
            || llvm::isa<llvm::ConstantPointerNull>(value))
            return 0;
        // A view passes its element pointer; `alias T*` binds a copy of the pointer value.
        if (!(target.Pointer || target.IsArrayView) || target.IsFunctionPointer || target.IsInterface
            || (target.IsAlias && !target.Pointer) || target.IsRvalueRef || target.IsCxxRefToPointer
            || target.CxxConstRef()
            || (IsCxxRecord(source.TypeName) && !source.Pointer && source.ConstArraySize == 0))
            return 0;
        const int depth = target.IsArrayView ? target.ElementPointerDepth() + 1
                                             : target.ValuePointerDepth();
        if (depth <= 0) return 0;
        // A literal (or a join of literals) into a pointer to another element type is a type
        // mismatch, reported as one; `u8"x"` is a `c8` literal.
        if (LiteralMismatchesPointee(value, source, target, depth)) return 0;
        return depth;
}

// Top-relative pointee const levels of `value` (bit 0 = `*value`) a conversion must keep.
uint32_t LLVMBackend::ConversionSourceConstLevels(const llvm::Value* value, const TypeAndValue& source,
    std::string& name) const
{
        uint32_t from = StoredConstLevels(value, name);
        // Joined pointer masks are the expression's composite type. Honor them for primitive and
        // void pointers; C++ record-pointer compatibility keeps its separate established rules.
        if (!IsCxxRecord(source.TypeName)) from |= DeclaredPointeeConstLevels(source);
        return from;
}

/*
 * The pointee ConstMask bits `auto q = value` deduces into `deduced`: exactly the levels the
 * typed `T q = value` check requires (ConversionDiscardsConst), so the auto copy keeps every
 * const a typed copy would refuse to drop - native transitive, C/C++ shallow, as decided there.
 */
uint32_t LLVMBackend::DeducedPointeeConstMask(const llvm::Value* value, const TypeAndValue& source,
    const TypeAndValue& deduced) const
{
        const int depth = ConstCheckedConversionDepth(value, source, deduced);
        if (depth <= 0) return 0;
        std::string name;
        const uint32_t from = ConversionSourceConstLevels(value, source, name);
        uint32_t mask = 0;
        for (int j = 0; j < depth && j < 32; ++j)
            if (((from >> j) & 1u) != 0) mask |= uint32_t{ 1 } << (depth - 1 - j);
        return mask;
}

/*
 * Whether the implicit conversion of pointer value `value` (expression type `source`) to the
 * declared pointer type `target` discards const (#5-#7). Fills both spellings for the message;
 * a value's own top-level const is not part of it. C++ const is shallow (CxxShallow causes).
 */
bool LLVMBackend::ConversionDiscardsConst(const llvm::Value* value, const TypeAndValue& source,
    const TypeAndValue& target, std::string& sourceSpelled, std::string& targetSpelled,
    bool exactTargetLevels, bool cxxSameClassConst) const
{
        const int depth = ConstCheckedConversionDepth(value, source, target);
        if (depth <= 0) return false;
        std::string name;
        uint32_t from = ConversionSourceConstLevels(value, source, name);
        // A C++ class pointer result (`const D* f()`) carries its pointee const on its type. A
        // same-class local inherits it; a base-class pointer or (`cxxSameClassConst`) a CFlat
        // `T*` parameter drops it, as in C++.
        if (depth == 1 && source.Pointer && source.ValuePointerDepth() == 1 && source.PointeeConstBit()
            && IsCxxRecord(source.TypeName) && IsCxxRecord(target.TypeName)
            && (cxxSameClassConst
                || ResolveTypeAlias(source.TypeName) != ResolveTypeAlias(target.TypeName)))
            from |= 1u;
        uint32_t to = 0;
        if (exactTargetLevels)
        {
            // Exact top-relative pointee levels: bit j = ConstMask bit (depth - 1 - j), no fill.
            for (int j = 0; j < depth; ++j)
                if (((target.ConstMask >> (depth - 1 - j)) & 1u) != 0) to |= uint32_t{ 1 } << j;
        }
        else
            to = DeclaredPointeeConstLevels(target);
        // A C++ `const char*` alias (`using Name = const char*`) keeps its pointee const.
        if (target.PointeeConstBit() && depth == 1) to |= 1u;
        if (!QualificationDiscardsConst(from, to, depth)) return false;
        TypeAndValue shown = source.TypeName.empty() || target.IsArrayView ? target : source;
        if (shown.Rare.engaged()) shown.Rare.mut().DiagnosticTypeName.clear();
        if (target.IsArrayView)
        {
            // Shown as a view of the source's element qualification.
            shown.ConstMask = 0;
            for (int j = 0; j < depth; ++j)
                if (((from >> j) & 1u) != 0) shown.ConstMask |= uint32_t{ 1 } << (depth - 1 - j);
        }
        else if (!shown.Pointer || shown.ValuePointerDepth() != depth)
        {
            // An array decays, `&x` and the like: show the source at the target's depth.
            shown.Pointer = true;
            shown.ElemPointer = depth >= 2;
            shown.PointerDepth = depth;
            shown.ConstArraySize = 0;
            if (shown.Rare.engaged()) shown.Rare.mut().ConstInnerDimensions.clear();
            shown.IsArrayView = false;
        }
        if (!target.IsArrayView)
        {
            shown.ConstMask = 0;
            for (int j = 0; j < depth; ++j)
                if (((from >> j) & 1u) != 0) shown.ConstMask |= uint32_t{ 1 } << (depth - 1 - j);
        }
        // A C level set no CFlat spelling covers (`int *const *`): spell it the C way.
        auto spellCWay = [&](const TypeAndValue& tv, uint32_t pointeeMask) {
            TypeAndValue base = tv;
            if (base.Rare.engaged()) base.Rare.mut().DiagnosticTypeName.clear();
            base.IsArrayView = false;
            base.Pointer = false;
            base.ElemPointer = false;
            base.PointerDepth = 0;
            base.ConstMask = 0;
            std::string spelled = ((pointeeMask & 1u) != 0 ? "const " : "") + SpellTypeForSymbolDump(*this, base);
            for (int k = 1; k <= depth; ++k)
                spelled += k < depth && ((pointeeMask >> k) & 1u) != 0 ? "* const" : "*";
            return spelled;
        };
        sourceSpelled = SpellTypeForSymbolDump(*this, shown);
        if (const uint32_t shownMask = shown.ConstMask & TypeAndValue::ConstBitsBelow(depth);
            (shownMask & (shownMask + 1u)) != 0)
        {
            sourceSpelled = spellCWay(shown, shownMask);
            // A view of C const elements: `int* const[]` (the last level is the view).
            if (target.IsArrayView)
            {
                sourceSpelled.pop_back();
                sourceSpelled += "[]";
            }
        }
        TypeAndValue declared = target;
        if (declared.Rare.engaged()) declared.Rare.mut().DiagnosticTypeName.clear();
        targetSpelled = SpellTypeForSymbolDump(*this, declared);
        const uint32_t pointeeMask = target.ConstMask & TypeAndValue::ConstBitsBelow(depth);
        if (exactTargetLevels && (pointeeMask & (pointeeMask + 1u)) != 0)
            targetSpelled = spellCWay(target, pointeeMask);
        return true;
}

void LLVMBackend::MarkPointeeQualification(llvm::Value* pointer, const TypeAndValue& tv,
                                           const std::string& name)
{
        auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(pointer);
        if (inst == nullptr || !inst->getType()->isPointerTy() || tv.TypeName.empty()) return;
        // Casts reuse the operand's instruction, so this access's own (outermost) type decides:
        // a const pointee re-qualifies even after an inner cast dropped it.
        if (ConstSlotPointeeIsConst(tv))
        {
            inst->setMetadata("cflat.const.cast", nullptr);
            inst->setMetadata("cflat.pointee.mutable", nullptr);
            inst->setMetadata("cflat.pointee.const",
                llvm::MDNode::get(*context, { llvm::MDString::get(*context, name) }));
        }
        else if (inst->getMetadata("cflat.const.cast") == nullptr)
        {
            inst->setMetadata("cflat.pointee.const", nullptr);
            inst->setMetadata("cflat.pointee.mutable", llvm::MDNode::get(*context, {}));
        }
}

llvm::Value* LLVMBackend::MarkCastQualification(llvm::Value* pointer, const TypeAndValue& tv,
                                                const std::string& text)
{
        if (pointer == nullptr || !pointer->getType()->isPointerTy()) return pointer;
        auto* inst = llvm::dyn_cast<llvm::Instruction>(pointer);
        // Storage itself (a slot, a global, a parameter) is shared by every use: stamp a copy.
        const uint32_t levels = DeclaredPointeeConstLevels(tv);
        if (inst == nullptr || llvm::isa<llvm::AllocaInst>(inst))
        {
            std::string current;
            const int depth = tv.IsArrayView ? tv.ElementPointerDepth() + 1
                                             : tv.ValuePointerDepth();
            const uint32_t depthMask = TypeAndValue::ConstBitsBelow(depth);
            if (builder->GetInsertBlock() == nullptr
                || ((StoredConstLevels(pointer, current) ^ levels) & depthMask) == 0)
                return pointer;
            // `(Point*)"nn"` stays the literal itself: the reinterpret is refused where it lands.
            if (LiteralMismatchesPointee(pointer, TypeAndValue{}, tv, depth)) return pointer;
            llvm::Value* zero = builder->getInt64(0);
            inst = llvm::GetElementPtrInst::Create(llvm::Type::getInt8Ty(*context), pointer,
                llvm::ArrayRef<llvm::Value*>(zero), llvm::Twine("cast.qual"));
            builder->Insert(inst);
            pointer = inst;
        }
        inst->setMetadata("cflat.pointee.const", nullptr);
        inst->setMetadata("cflat.pointee.mutable", nullptr);
        inst->setMetadata("cflat.const.cast", llvm::MDNode::get(*context,
            { llvm::MDString::get(*context, text),
              llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(llvm::Type::getInt32Ty(*context), levels)) }));
        return pointer;
}

bool LLVMBackend::FindNativeConstField(const std::string& typeName, std::string& field) const
{
        if (IsCxxRecord(typeName)) return false;
        auto it = dataStructures.find(typeName);
        if (it == dataStructures.end()) return false;
        for (const auto& f : it->second.StructFields)
        {
            // A const C++ class member counts too (clang deletes the copy assignment).
            if (f.IsConstObject())
            {
                field = f.VariableName;
                return true;
            }
            // By-value members only: a pointer or view refers to someone else's object.
            if (!f.Pointer && !f.IsArrayView && f.TypeName != typeName
                && FindNativeConstField(f.TypeName, field))
                return true;
        }
        return false;
}

bool LLVMBackend::BorrowProofRetiredByRebind(const NamedVariable& nv) const
{
        if (!nv.ReboundToOwnedValue || nv.RarePtrs.get().ReboundBlock == nullptr) return false;
        auto* here = builder->GetInsertBlock();
        // Parent pairing so a recycled block address cannot match across functions.
        if (here == nullptr || nv.RarePtrs.get().ReboundFunction != here->getParent()) return false;
        return nv.RarePtrs.get().ReboundBlock == here;
    }

bool LLVMBackend::OwningLocalCopyStillAliases(const NamedVariable& nv) const
{
        if (!nv.BorrowsOwningLocal || nv.RareFields.get().OwningLocalOrigin.empty()) return false;
        if (nv.IsOwning || (nv.PointerRebound && nv.RarePtrs.get().AssignBorrowBlock == nullptr)) return false;
        const NamedVariable* src = FindVariableByStorage(nv.RarePtrs.get().OwningLocalStorage);
        return src != nullptr && src->IsOwning && !src->PointerRebound;
    }

void LLVMBackend::RetargetOwningLocalCopies(const llvm::Value* fromSlot,
        const std::string& newOwner, llvm::Value* newSlot)
{
        if (fromSlot == nullptr || newSlot == nullptr) return;
        for (auto& frame : stackNamedVariable)
            for (auto& [varName, nv] : frame.namedVariable)
                if (nv.BorrowsOwningLocal && nv.RarePtrs.get().OwningLocalStorage == fromSlot)
                {
                    nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::OwningLocalStorage, newSlot);
                    if (!newOwner.empty() || nv.RareFields.engaged())
                        nv.RareFields.mut().OwningLocalOrigin = newOwner;
                }
    }

std::vector<llvm::Value*> LLVMBackend::JoinArmValues(const llvm::Value* joined) const
{
        // Leaf arms of a join, flattened through nested ?: / ?? / phi joins (visited guards phi cycles).
        std::vector<llvm::Value*> arms;
        std::unordered_set<const llvm::Value*> visited;
        std::function<void(const llvm::Value*, bool)> collect = [&](const llvm::Value* value, bool top) {
            if (!visited.insert(value).second) return;
            std::vector<llvm::Value*> direct;
            if (const auto* select = llvm::dyn_cast_or_null<llvm::SelectInst>(value))
            {
                direct.push_back(const_cast<llvm::Value*>(select->getTrueValue()));
                direct.push_back(const_cast<llvm::Value*>(select->getFalseValue()));
            }
            else if (const auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(value))
            {
                for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                    direct.push_back(phi->getIncomingValue(i));
            }
            else if (const auto* join = FindNullCoalesceJoin(value))
            {
                for (const auto& arm : join->Arms) direct.push_back(arm.Value);
            }
            else
            {
                if (!top) arms.push_back(const_cast<llvm::Value*>(value));
                return;
            }
            for (const llvm::Value* arm : direct) collect(arm, false);
        };
        collect(joined, true);
        return arms;
    }

const LLVMBackend::NamedVariable* LLVMBackend::FindOwningLocalCopyJoinArm(const llvm::Value* joined) const
{
        for (const llvm::Value* arm : JoinArmValues(joined))
        {
            const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
            if (load == nullptr) continue;
            const NamedVariable* copy = FindVariableByStorage(load->getPointerOperand());
            if (copy != nullptr && copy->BorrowsOwningLocal && OwningLocalCopyStillAliases(*copy))
                return copy;
        }
        return nullptr;
    }

void LLVMBackend::ConsumeOwningLocalJoinArms(llvm::Value* joined, bool markMovedSources,
                                              llvm::Value* destination)
{
        if (joined == nullptr || !joined->getType()->isPointerTy()) return;
        const NullCoalesceJoin* coalesce = FindNullCoalesceJoin(joined);
        // Only a direct (unnested) '??' LHS load is taken whenever non-null; see MarkVariableMoved below.
        const llvm::Value* coalesceLhs = coalesce != nullptr && !coalesce->Arms.empty()
            ? coalesce->Arms.front().Value : nullptr;
        const auto arms = JoinArmValues(joined);
        for (size_t i = 0; i < arms.size(); i++)
        {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arms[i]);
            if (load == nullptr || load->getType() != joined->getType() || IsMovedOutPtrValue(arms[i]))
                continue;
            llvm::Value* slot = load->getPointerOperand();
            if (slot == destination) continue;
            const NamedVariable* owner = FindVariableByStorage(slot);
            if (owner == nullptr || !owner->IsOwning || owner->IsBorrowed || owner->IsAliasBorrow
                || owner->TypeAndValue.IsAlias || owner->BorrowsOwningLocal
                || !owner->TypeAndValue.Pointer)
                continue;
            const std::string name = FindVariableNameByStorage(slot);
            if (name.empty()) continue;
            // Null the slot only when the join yielded this arm; the other arm keeps its owner.
            llvm::Value* current = builder->CreateLoad(joined->getType(), slot);
            llvm::Value* taken = builder->CreateICmpEQ(joined, current);
            builder->CreateStore(builder->CreateSelect(taken,
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(joined->getType())),
                current), slot);
            // The '??' LHS is taken whenever it is non-null, so its compile-time move is exact; a
            // ternary or RHS arm may stay live, so only its runtime slot is nulled.
            if (markMovedSources || (coalesceLhs != nullptr && arms[i] == coalesceLhs))
                MarkVariableMoved(name);
        }
    }

std::string LLVMBackend::FindVariableNameByStorage(const llvm::Value* slot) const
{
        // The oldest binding on the slot names it (same order as FindVariableByStorage).
        if (slot == nullptr) return {};
        std::string name;
        const NamedVariable* found = nullptr;
        auto consider = [&](const std::string& varName, const NamedVariable& nv) {
            if (nv.Storage == slot && (found == nullptr || BindOrderKey(nv) < BindOrderKey(*found)))
            {
                found = &nv;
                name = varName;
            }
        };
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [varName, nv] : frame.namedVariable) consider(varName, nv);
            for (const auto& [varName, nv] : frame.functionArgument) consider(varName, nv);
        }
        return name;
    }

bool LLVMBackend::IsProvablyNonOwningPointerLoad(llvm::Value* value) const
{
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        if (load == nullptr || !load->getType()->isPointerTy()) return false;
        auto* slot = load->getPointerOperand();
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [varName, nv] : frame.namedVariable)
                if (nv.Storage == slot) return !nv.IsOwning;
            for (const auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == slot) return !nv.IsOwning;
        }
        return false;
    }

bool LLVMBackend::IsOwningFieldAddress(const llvm::GetElementPtrInst* fieldAddr) const
{
        auto* st = llvm::dyn_cast<llvm::StructType>(fieldAddr->getSourceElementType());
        if (st == nullptr || !st->hasName() || fieldAddr->getNumIndices() == 0) return true;
        // The core `unique<T>` wrapper owns the pointer it holds: a load through it is owning.
        const std::string name = st->getStructName().str();
        if (name.rfind("unique", 0) == 0 || IsCoreUniqueType(name)) return true;
        auto* idx = llvm::dyn_cast<llvm::ConstantInt>(fieldAddr->getOperand(fieldAddr->getNumOperands() - 1));
        if (idx == nullptr) return true;
        return IsOwningStructField(name, static_cast<unsigned>(idx->getZExtValue()));
    }

bool LLVMBackend::IsOwningStructField(const std::string& structName, unsigned index) const
{
        auto it = dataStructures.find(structName);
        if (it == dataStructures.end() || index >= it->second.StructFields.size()) return true;
        const auto& field = it->second.StructFields[index];
        if (field.IsAlias) return false;  // a borrowed reference to storage owned elsewhere
        // `unique T*` owns its pointee (a core `unique<T>` field too); a plain T* is a borrow.
        return field.IsUnique || IsCoreUniqueType(field.TypeName);
    }

std::string UnprovenInterfaceReturnText(const LLVMBackend& compiler, const std::string& ifaceName)
{
        return std::format("cannot prove the returned interface '{}' does not borrow from a local - its "
            "provenance is beyond what the compiler tracks; return a heap object or a global, or shorten "
            "the chain it flows through", SpellType(compiler, LLVMBackend::TypeAndValue{ .TypeName = ifaceName }));
    }

bool LLVMBackend::IsFunctionArgumentStorage(llvm::Value* storage) const
{
        if (storage == nullptr) return false;
        for (const auto& frame : stackNamedVariable)
            for (const auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == storage) return true;
        return false;
    }

bool LLVMBackend::IsBorrowStringParamStorage(llvm::Value* storage)
{
        if (storage == nullptr) return false;
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == storage)
                    return nv.TypeAndValue.TypeName == "string"
                        && !nv.TypeAndValue.IsMove
                        && !nv.IsOwningString && !nv.IsOwning;
        }
        return false;
    }

void LLVMBackend::CreateReturnCall(llvm::Value* value, llvm::Value* returnedLocalStorage,
                                   const std::string& interfaceReturnStructName,
                                   bool srcIsUnsigned,
                                   const std::string& sourceTypeName,
                                   bool sourceZeroFilled,
                                   const TypeAndValue* autoType, llvm::Value* autoCount)
{
        if (!IsInsertBlockLive())
            return;

        // If returning an owned variable loaded from a local alloca, suppress its cleanup
        // so we don't free the value before the caller receives it.
        // The loaded snapshot in `value` already captures the pointer; the caller takes ownership.
        NamedVariable* ownedStringReturnVar = nullptr;
        NamedVariable* ownedPtrReturnVar    = nullptr;
        // The returned owner was a borrow-suppressed one (only its runtime flag is cleared on return).
        bool ownedPtrReturnSuppressed = false;
        if (value)
        {
            if (auto* loadInst = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                auto* srcAlloca = loadInst->getPointerOperand();
                [&]() {
                    for (auto& frame : stackNamedVariable)
                    {
                        for (auto& [varName, nv] : frame.namedVariable)
                        {
                            // Returning a whole string LOCAL is a MOVE to the caller: zero the
                            // source so its always-run scope-exit destructor is a no-op on the
                            // moved-out value (the runtime owned bit rides along in `value`, so
                            // the caller frees iff the local owned its buffer) - the same
                            // zero-the-source discipline every other value type uses. A local
                            // that merely BORROWS an owned field (BorrowsOwnedString) is left
                            // alone: the owning struct frees that buffer, and the borrow's bit
                            // was already cleared at the return site.
                            if (nv.Storage == srcAlloca && nv.TypeAndValue.TypeName == "string"
                                && !nv.BorrowsOwnedString)
                            {
                                ownedStringReturnVar = &nv;
                                builder->CreateStore(
                                    llvm::Constant::getNullValue(loadInst->getType()), srcAlloca);
                                return;
                            }
                            if (nv.Storage == srcAlloca && IsOwnedAtScopeExit(nv))
                            {
                                ownedPtrReturnVar = &nv;
                                ownedPtrReturnSuppressed = !nv.IsOwning;
                                if (nv.IsOwning) nv.IsOwning = false;  // suppress cleanup on return path
                                else nv.BorrowSuppressedOwner = false;
                                return;
                            }
                        }
                        for (auto& [varName, nv] : frame.functionArgument)
                        {
                            // A declared `move string` param owns its buffer (the call site
                            // copies a non-owned argument), so `return (string)p` moves it too.
                            if (nv.Storage == srcAlloca && !nv.TypeAndValue.Pointer
                                && ((nv.IsOwningString && nv.TypeAndValue.IsConsumeInferredSink)
                                    || nv.TypeAndValue.IsMove)
                                && ResolveTypeAlias(nv.TypeAndValue.TypeName) == "string")
                            {
                                ownedStringReturnVar = &nv;
                                builder->CreateStore(
                                    llvm::Constant::getNullValue(loadInst->getType()), srcAlloca);
                                return;
                            }
                            if (nv.Storage == srcAlloca && IsOwnedAtScopeExit(nv))
                            {
                                ownedPtrReturnVar = &nv;
                                ownedPtrReturnSuppressed = !nv.IsOwning;
                                if (nv.IsOwning) nv.IsOwning = false;  // suppress cleanup on return path
                                else nv.BorrowSuppressedOwner = false;
                                return;
                            }
                        }
                    }
                }();
            }

            // Interface locals are represented as SSA fat values rather than load-backed
            // slots. A returned local still transfers its box to the caller, so suppress
            // the scope cleanup using the storage identity threaded by the return site.
            // A returned box must not be freed by a `move IFace` binding that still holds it.
            DisarmDeclaredMoveInterfacesHolding(value, nullptr);
            if (returnedLocalStorage != nullptr
                && value->getType() == GetFatPtrType())
            {
                for (auto& frame : stackNamedVariable)
                {
                    for (auto& [varName, nv] : frame.namedVariable)
                    {
                        if (nv.Storage == returnedLocalStorage
                            && nv.TypeAndValue.IsFatInterfaceValue() && nv.IsOwning)
                        {
                            ownedPtrReturnVar = &nv;
                            nv.IsOwning = false;
                            break;
                        }
                    }
                    if (ownedPtrReturnVar != nullptr) break;
                }
            }
        }

        // Returning a struct VALUE local whose full-destructor frees members (owned string
        // fields, value containers, ...): the by-value snapshot in `value` carries those member
        // pointers to the caller, so the local's destructor must be skipped here or the returned
        // value dangles (and double-frees when the caller destroys it). Suppress only for the
        // return-path destructor walk. Mirrors the owned-string / owned-pointer cases above.
        llvm::Value* prevStructSkip = returnedStructDtorSkipAlloca;
        // An explicit `return move x` zero-filled x: its destructor runs on the zero state.
        if (value && !ownedStringReturnVar && !ownedPtrReturnVar && !sourceZeroFilled)
        {
            llvm::Value* srcAlloca = returnedLocalStorage;
            if (srcAlloca == nullptr)
                if (auto* loadInst = llvm::dyn_cast<llvm::LoadInst>(value))
                    srcAlloca = loadInst->getPointerOperand();
            if (srcAlloca != nullptr)
            {
                bool found = false;
                for (auto& frame : stackNamedVariable)
                {
                    for (auto& [varName, nv] : frame.namedVariable)
                    {
                        if (nv.Storage == srcAlloca && !nv.TypeAndValue.Pointer
                            && nv.TypeAndValue.TypeName != "string"
                            && GetOrCreateFullDestructor(nv.TypeAndValue.TypeName) != nullptr)
                        {
                            returnedStructDtorSkipAlloca = srcAlloca;
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                }
            }
        }

        // Emit destructors for all scopes from innermost out to the function boundary, through
        // the shared cleanup chain when the frame is large enough to pay for it.
        if (!ChainReturnCleanups(value))
            for (auto it = stackNamedVariable.rbegin(); it != stackNamedVariable.rend(); ++it)
            {
                EmitDestructorsForScope(*it);
                if (it->isFunction) break;
            }

        // Restore flags (clean state, though the scope is about to be popped anyway).
        // The returned string local was moved out by zeroing its storage (not by toggling
        // IsOwningString), so nothing to restore for it - its always-run dtor now no-ops on
        // the zeroed value.
        if (ownedPtrReturnVar && ownedPtrReturnSuppressed)
            ownedPtrReturnVar->BorrowSuppressedOwner = true;
        else if (ownedPtrReturnVar)
            ownedPtrReturnVar->IsOwning = true;
        returnedStructDtorSkipAlloca = prevStructSkip;

        // Auto return-type inference: record the (BB, value) pair so the caller can
        // unify types after body emission. Terminate the BB with a placeholder
        // 'unreachable' that will be replaced with a real 'ret' once the inferred
        // signature is known and BBs are spliced onto the new function.
        if (IsAutoReturnCaptureActive())
        {
            auto* placeholder = builder->CreateUnreachable();
            autoReturnCapture->Sites.push_back(
                { builder->GetInsertBlock(), value, placeholder, sourceTypeName,
                  autoType != nullptr ? *autoType : TypeAndValue{}, autoCount });
            return;
        }
        // LAMRET probe: a return of the probed lambda is never a real `ret` (its type is not known yet).
        if (lambdaInferProbeFn != nullptr && currentFunction == lambdaInferProbeFn)
        {
            builder->CreateUnreachable();
            return;
        }

        if (autoVaListAlloca)
            CreateVaEnd(autoVaListAlloca);

        // Interface return: a returned concrete-implementer POINTER reaches here as a bare
        // pointer (the loaded owning local). Its scope-exit free was already suppressed by the
        // owned-pointer block above (the load made the variable look returned), so ownership
        // moves to the caller exactly as a plain `return ptr;` would. Box it into the interface
        // fat pointer { vtable, data } now, after the destructor walk. The value-operand and
        // already-boxed-interface cases are handled at the return site (MainListener).
        if (!interfaceReturnStructName.empty() && value)
        {
            auto* fatTy = GetFatPtrType();
            if (currentFunction->getReturnType() == fatTy && value->getType() != fatTy)
            {
                auto* vtable = GetOrCreateVTable(interfaceReturnStructName, currentFunctionReturnTypeName);
                value = BuildInterfaceFatValue(vtable, value);
            }
        }

        // The owner's own slot is settled above, so only the value changes type here.
        if (value != nullptr && !currentFunctionReturnTV.Pointer && !currentFunctionReturnTV.IsAlias)
            value = ReturnedOwnerAsUniqueInterface(value);

        if (value == nullptr)
            builder->CreateRetVoid();
        else
        {
            auto* retTy = currentFunction->getReturnType();
            // Wrap raw i8* string literals into string struct when returning string
            auto* strTy = llvm::StructType::getTypeByName(*context, "string");
            llvm::Type* abiRetStructTy = currentFunctionAbiRecipe.hasLowering
                ? currentFunctionAbiRecipe.retSlot.structTy : nullptr;
            if (strTy && (retTy == strTy || abiRetStructTy == strTy) && value->getType() != strTy)
            {
                auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
                if (value->getType() == ptrTy)
                {
                    if (auto* c = llvm::dyn_cast<llvm::Constant>(value); (c && IsStringLiteralConstant(c))
                        || IsStringLiteralOffset(value))
                        value = WrapStringLiteralAsString(value);
                    else if (!VisibleOperatorCandidates("operator string", "char").empty())
                    {
                        NamedVariable argNV;
                        argNV.Primary = value;
                        argNV.BaseType = ptrTy;
                        argNV.TypeAndValue = { "char", "", true, false };
                        value = CreateOverloadedConversionOperatorCall(
                            "operator string", { argNV }, "char");
                    }
                }
            }
            if (currentFunctionAbiRecipe.hasLowering
                && currentFunctionAbiRecipe.retSlot.kind != AbiSlot::Direct)
            {
                const AbiSlot& s = currentFunctionAbiRecipe.retSlot;
                if (s.structTy == nullptr)
                    LogErrorMessage("cannot lower extern return value for the active C ABI recipe");
                value = Upconvert(value, s.structTy, srcIsUnsigned);
                if (value == nullptr || value->getType() != s.structTy)
                    LogErrorMessage("cannot return this value from extern function: it does not match the C ABI return aggregate");
                if (s.kind == AbiSlot::SRetReturn)
                {
                    const unsigned sretIdx = SRetArgIndex(currentFunctionAbiRecipe);
                    if (currentFunction->arg_size() <= sretIdx)
                        LogErrorMessage("cannot lower extern sret return: missing hidden return slot");
                    builder->CreateStore(value, currentFunction->getArg(sretIdx));
                    builder->CreateRetVoid();
                    return;
                }
                auto* slot = AllocaAtEntry(s.structTy, nullptr, "abi.ret", s.align);
                builder->CreateStore(value, slot);
                if (s.kind == AbiSlot::CoerceToInt)
                {
                    builder->CreateRet(LoadCoerceAt(slot, s.coerceTy, 0));
                    return;
                }
                if (s.kind == AbiSlot::CoercePair)
                {
                    llvm::Value* aggregate = llvm::UndefValue::get(retTy);
                    aggregate = builder->CreateInsertValue(aggregate, LoadCoerceAt(slot, s.coerceTy, 0), { 0u });
                    aggregate = builder->CreateInsertValue(aggregate, LoadCoerceAt(slot, s.coerceTy2, 8), { 1u });
                    builder->CreateRet(aggregate);
                    return;
                }
                LogErrorMessage("cannot lower extern return value for the active C ABI recipe");
            }
            // `return x` initializes the return object under the ASSIGNMENT rules, so a scalar
            // returned from a simd<T,N> function splats across the lanes just like a store does.
            if (auto* rvt = llvm::dyn_cast<llvm::FixedVectorType>(retTy);
                rvt != nullptr && !value->getType()->isVectorTy()
                && (value->getType()->isIntegerTy() || value->getType()->isFloatingPointTy()))
            {
                value = SplatScalarToVectorType(value, rvt, srcIsUnsigned,
                    currentFunctionReturnTV.IsUnsignedInteger() != -1);
            }
            value = Upconvert(value, retTy, srcIsUnsigned);
            // Upconvert only widens; handle narrowing int -> bool explicitly (same as CreateAssignment).
            // Warn: CFlat requires explicit narrowing - write "return expr != 0;" instead.
            if (retTy == builder->getInt1Ty() && value->getType()->isIntegerTy() && value->getType() != retTy)
            {
                LogErrorMessage("implicit int-to-bool conversion on return - use '!= 0' to make narrowing explicit");
                value = builder->CreateICmpNE(value, llvm::ConstantInt::get(value->getType(), 0), "tobool");
            }
            // Narrowing integer return (`u8 f(u8 x) { return -x; }`, whose operand C-promotes to
            // i32): truncate into the declared type exactly as CreateAssignment does for a store.
            else if (retTy->isIntegerTy() && value->getType()->isIntegerTy()
                     && value->getType() != retTy)
            {
                value = CreateCast(value, retTy, !srcIsUnsigned);
            }
            // Backstop: anything still mismatched would be an unreadable module-verifier dump.
            if (value->getType() != retTy)
            {
                LogErrorMessage("cannot return this value: its type does not match the declared "
                                "return type of function '{}'", { SpellType(*this,
                                    TypeAndValue{ .TypeName = FindFunctionSourceName(currentFunction) }) });
            }
            builder->CreateRet(value);
        }
    }

void LLVMBackend::BeginAutoReturnCapture(llvm::Function* function)
{ autoReturnCapture.emplace(AutoReturnCapture{ function, {} }); }

std::vector<LLVMBackend::AutoReturnSite> LLVMBackend::EndAutoReturnCapture()
{
        std::vector<AutoReturnSite> sites;
        if (autoReturnCapture) sites = std::move(autoReturnCapture->Sites);
        autoReturnCapture.reset();
        return sites;
    }

bool LLVMBackend::IsAutoReturnCaptureActive() const
{ return autoReturnCapture.has_value() && autoReturnCapture->Function == currentFunction; }

bool LLVMBackend::SameInferredReturnType(const TypeAndValue& a, const TypeAndValue& b) const
{
        // `i32*` and `int*`, `long*` and `i64*`, an alias and its target are one type.
        const auto canonical = [&](const std::string& name) {
            return CanonicalPointeeTypeName(ResolveTypeAlias(name));
        };
        if (a.IsFunctionPointer != b.IsFunctionPointer) return false;
        if (a.IsFunctionPointer && !a.Rare.get().FuncPtrReturnTypeName.empty()
            && FuncPtrSpellingOf(a) != FuncPtrSpellingOf(b))
            return false;
        return canonical(a.TypeName) == canonical(b.TypeName) && a.ValuePointerDepth() == b.ValuePointerDepth()
            && a.IsMove == b.IsMove && a.IsAlias == b.IsAlias && a.IsArrayView == b.IsArrayView
            && a.FunctionReturnConstMask() == b.FunctionReturnConstMask();
}

std::string LLVMBackend::SpellInferredReturnType(const TypeAndValue& type) const
{
        if (type.IsFunctionPointer && !type.Pointer && !type.Rare.get().FuncPtrReturnTypeName.empty())
            return (type.IsThinFnPtr() ? "function<" : "Lambda<") + FuncPtrSpellingOf(type) + ">";
        std::string name = SpellType(*this, type);
        if (type.Pointer && (type.ConstMask & 1) != 0 && name.find("const") == std::string::npos)
            name = "const " + name;
        return type.IsMove && !name.starts_with("move ") ? "move " + name : name;
}

std::string LLVMBackend::InferredReturnMismatch(const std::string& site, const std::string& first) const
{
        return std::format("this return gives '{}' but an earlier return gives '{}'", site, first);
}

const LLVMBackend::AutoReturnSite* LLVMBackend::FirstAutoNamedPointerSite() const
{
        if (!autoReturnCapture) return nullptr;
        for (const auto& site : autoReturnCapture->Sites)
            if (site.Value != nullptr && site.Value->getType()->isPointerTy()
                && !site.Type.TypeName.empty() && site.Type.TypeName != "nullptr")
                return &site;
        return nullptr;
}

namespace
{
    using ReceiverPath = LLVMBackend::ReceiverPath;

    // Where a receiver path lands: its declared type when the walk could follow it, and how many
    // pointers it went through (0 = the receiver's own storage, 1 = what its pointers reach).
    struct ReceiverWalk
    {
        bool Known = false;
        LLVMBackend::TypeAndValue Type;
        int Derefs = 0;
        // A call result codegen has not decided yet that may be writable: any use is a write.
        bool Undecided = false;
    };

    bool ReceiverPointerLike(const LLVMBackend::TypeAndValue& tv)
    {
        if (tv.IsInterface || tv.IsFunctionPointer) return false;
        return tv.Pointer || tv.PointerDepth > 0 || tv.IsArrayView || tv.ConstArraySize > 0;
    }

    LLVMBackend::TypeAndValue ReceiverPointee(const LLVMBackend::TypeAndValue& tv)
    {
        LLVMBackend::TypeAndValue e = tv;
        e.ConstArraySize = 0;
        e.ConstMask = 0;
        if (tv.IsArrayView)
        {
            e.IsArrayView = false;
            e.Pointer = tv.ElementPointerDepth() > 0;
            e.PointerDepth = tv.ElementPointerDepth();
        }
        else if (tv.ValuePointerDepth() >= 2)
        {
            e.Pointer = true;
            e.PointerDepth = tv.ValuePointerDepth() - 1;
        }
        else
        {
            e.Pointer = false;
            e.PointerDepth = 0;
        }
        e.ElemPointer = e.Pointer && e.PointerDepth >= 2;
        return e;
    }

    // The level a pointer parameter reaches first is const (C spelled levels included).
    bool ReceiverParamPointeeConst(const LLVMBackend::TypeAndValue& p)
    {
        if (p.PointeeConstBit()) return true;
        const int depth = p.ValuePointerDepth();
        return depth >= 1 && ((p.ConstMask >> (depth - 1)) & 1u) != 0;
    }
}

void LLVMBackend::RecordReceiverScanFacts(const std::string& uniqueName, ReceiverScanFacts facts)
{
    if (uniqueName.empty()) return;
    // A function seen for the first time may be a new candidate anywhere.
    if (receiverScanFacts_.count(uniqueName) != 0) ForgetReadOnlyMethod(uniqueName);
    else readOnlyMethodMemo_.clear();
    if (facts.File.empty()) facts.File = sourceFileName;
    receiverScanFacts_[uniqueName] = std::move(facts);
}

// Drops the answer for this function and every answer that was computed from it.
void LLVMBackend::ForgetReadOnlyMethod(const std::string& uniqueName)
{
    std::vector<std::string> pending{ uniqueName };
    while (!pending.empty())
    {
        const std::string name = std::move(pending.back());
        pending.pop_back();
        readOnlyMethodMemo_.erase(name);
        if (auto users = readOnlyDependents_.find(name); users != readOnlyDependents_.end())
        {
            pending.insert(pending.end(), users->second.begin(), users->second.end());
            readOnlyDependents_.erase(users);
        }
    }
}

bool LLVMBackend::IsNativeReceiverMethod(const FunctionSymbol& method) const
{
    if (method.IsCxx || method.Parameters.empty()) return false;
    if (!method.IsMethod && receiverScanFacts_.count(method.UniqueName) == 0
        && method.ConstMethodState == 0)
        return false;
    const TypeAndValue& self = method.Parameters.front();
    return self.Pointer && self.VariableName == self.TypeName + "__"
        && dataStructures.count(self.TypeName) != 0 && !IsCxxRecord(self.TypeName);
}

bool LLVMBackend::IsReadOnlyMethod(const FunctionSymbol& method)
{
    if (method.IsCxx) return method.CxxConst;
    // Explicit `const`: its body was checked against a `(const S)*` this (#9), so it is read-only.
    if (method.IsExplicitConstMethod()) return true;
    if (auto memo = readOnlyMethodMemo_.find(method.UniqueName); memo != readOnlyMethodMemo_.end())
        return memo->second;
    // No body facts (a cached core method): the cache's answer. A native method nothing ever
    // scanned is not presumed read-only.
    if (receiverScanFacts_.count(method.UniqueName) == 0) return method.ConstMethodState == 1;

    auto fieldOf = [&](const std::string& structName, const std::string& name,
                       TypeAndValue& out) -> bool {
        auto sd = dataStructures.find(structName);
        if (sd == dataStructures.end()) return false;
        for (const auto& field : sd->second.StructFields)
            if (field.VariableName == name) { out = field; return true; }
        for (const auto& bit : sd->second.Bitfields)
            if (bit.Name == name) { out = TypeAndValue{}; out.TypeName = bit.TypeName; return true; }
        return false;
    };
    auto nativeStruct = [&](const std::string& name) {
        return dataStructures.count(name) != 0 && !IsCxxRecord(name) && !IsInterfaceType(name);
    };
    // The answer being computed, and the return summaries being evaluated for it.
    std::string current;
    std::vector<std::string> evaluating;
    auto consulted = [&](const std::string& name) {
        readOnlyDependents_[name].push_back(current);
        if (!evaluating.empty()) readOnlyDependents_[name].push_back(evaluating.back());
    };
    // Codegen's own overload choice at a call site of `owner`'s body: null until that body was
    // emitted, or when the site never reached overload resolution (the caller falls back).
    auto chosen = [&](const std::string& owner, const void* site) -> const FunctionSymbol* {
        if (receiverBodiesEmitted_.count(owner) == 0)
        {
            consulted(owner);
            ++receiverFallbackConsults_;
            return nullptr;
        }
        if (site == nullptr) return nullptr;
        auto body = receiverCallResolution_.find(owner);
        if (body == receiverCallResolution_.end()) return nullptr;
        auto at = body->second.find(site);
        if (at == body->second.end()) return nullptr;
        auto symbolIn = [&](const std::vector<FunctionSymbol>& list) -> const FunctionSymbol* {
            for (const auto& sym : list)
                if (sym.UniqueName == at->second.second) return &sym;
            return nullptr;
        };
        if (auto it = functionTable.find(at->second.first); it != functionTable.end())
            if (const auto* sym = symbolIn(it->second)) return sym;
        for (const auto& [key, list] : functionTable)
            if (const auto* sym = symbolIn(list)) return sym;
        return nullptr;
    };
    auto methodsOf = [&](const std::string& typeName, const std::string& member, size_t arity) {
        std::vector<const FunctionSymbol*> out;
        auto it = functionTable.find(member);
        if (it == functionTable.end()) return out;
        for (const auto& sym : it->second)
            if (IsNativeReceiverMethod(sym) && sym.Parameters.front().TypeName == typeName
                && (sym.Parameters.size() - 1 >= arity || sym.Variadic))
                out.push_back(&sym);
        return out;
    };
    // A call result that is an alias or a pointer to non-const can be written through.
    auto resultWritable = [](const FunctionSymbol& callee) {
        if (callee.ReturnsAlias) return !callee.ReturnType.IsConstObject();
        return ReceiverPointerLike(callee.ReturnType) && !ReceiverParamPointeeConst(callee.ReturnType);
    };
    // The native struct a member call reaches through at most one pointer, with that pointer count.
    auto callObject = [&](const ReceiverWalk& w, std::string& typeName, int& derefs) {
        derefs = w.Derefs;
        if (w.Type.Pointer && w.Type.PointerDepth <= 1 && !w.Type.ElemPointer) derefs++;
        else if (w.Type.Pointer) return false;
        if (derefs >= 2 || w.Type.IsInterface || IsInterfaceType(w.Type.TypeName)) return false;
        typeName = w.Type.TypeName;
        return true;
    };

    // Null when the path is not rooted at the receiver (a bare name the struct has no field for,
    // a by-value copy, a call result that cannot reach the object).
    std::function<std::optional<ReceiverWalk>(const std::string&, const ReceiverScanFacts&,
                                              const ReceiverPath&, int)> walk;
    /*
     * Return provenance: an alias / pointer result is the receiver's storage unless every return
     * (each `?:` arm on its own) is rooted elsewhere (global, unassigned parameter, literal,
     * `new`). Solved as a least fixed point over returned calls, so a cycle adds nothing; unknown,
     * no body facts or nesting past 256 count as the receiver's (fail closed).
     */
    std::unordered_map<std::string, bool> provenance;
    int provenanceNesting = 0;
    bool provenanceChanged = false;
    auto evaluateProvenance = [&](const std::string& unique) {
        const ReceiverScanFacts& facts = receiverScanFacts_.at(unique);
        evaluating.push_back(unique);
        bool fromReceiver = false;
        for (const auto& r : facts.Returns)
        {
            if (r.Kind == 1) continue;
            if (r.Kind == 2 || walk(unique, facts, r.Source, 0).has_value())
            {
                fromReceiver = true;
                break;
            }
        }
        evaluating.pop_back();
        return fromReceiver;
    };
    std::function<bool(const FunctionSymbol&)> resultIsReceiver = [&](const FunctionSymbol& callee) -> bool {
        const std::string& unique = callee.UniqueName;
        consulted(unique);
        if (receiverScanFacts_.count(unique) == 0 || provenanceNesting > 256) return true;
        if (auto it = provenance.find(unique); it != provenance.end()) return it->second;
        provenance[unique] = false;
        ++provenanceNesting;
        const bool value = evaluateProvenance(unique);
        --provenanceNesting;
        if (value)
        {
            provenance[unique] = true;
            provenanceChanged = true;
        }
        // Outermost query: re-evaluate the still-false summaries until nothing changes (one of
        // them may have read another's in-progress answer).
        while (provenanceNesting == 0 && provenanceChanged)
        {
            provenanceChanged = false;
            std::vector<std::string> open;
            for (const auto& [name, isReceiver] : provenance)
                if (!isReceiver) open.push_back(name);
            ++provenanceNesting;
            for (const auto& name : open)
                if (!provenance[name] && evaluateProvenance(name))
                {
                    provenance[name] = true;
                    provenanceChanged = true;
                }
            --provenanceNesting;
        }
        return provenance[unique];
    };
    walk = [&](const std::string& owner, const ReceiverScanFacts& facts, const ReceiverPath& path,
               int depth) -> std::optional<ReceiverWalk> {
        const std::string& structName = facts.StructName;
        ReceiverWalk w;
        if (path.Result >= 0)
        {
            if (depth > 16 || static_cast<size_t>(path.Result) >= facts.Results.size())
            {
                w.Undecided = true;
                return w;
            }
            const auto& call = facts.Results[path.Result];
            std::string typeName = structName;
            int derefs = 0;
            if (call.Implicit)
            {
                TypeAndValue field;
                if (fieldOf(structName, call.Member, field)) return std::nullopt;
            }
            else
            {
                auto r = walk(owner, facts, call.Receiver, depth + 1);
                if (!r.has_value() || r->Undecided) return r;
                if (!r->Known || !callObject(*r, typeName, derefs) || !nativeStruct(typeName)) return std::nullopt;
            }
            if (const auto* callee = chosen(owner, call.Site))
            {
                if (!IsNativeReceiverMethod(*callee) || !resultWritable(*callee)
                    || !resultIsReceiver(*callee))
                    return std::nullopt;
                w.Type = callee->ReturnType;
                w.Type.IsAlias = false;
                w.Derefs = derefs;
            }
            else
            {
                // Not decided by codegen yet: any overload handing back a writable result counts.
                bool writable = false;
                for (const auto* callee : methodsOf(typeName, call.Member, call.Arity))
                    writable = writable || resultWritable(*callee);
                if (!writable) return std::nullopt;
                w.Undecided = true;
                return w;
            }
        }
        else if (path.IsThis) w.Type.TypeName = structName;
        else if (!fieldOf(structName, path.Root, w.Type)) return std::nullopt;
        w.Known = true;
        for (const auto& step : path.Steps)
        {
            if (step == "=")
            {
                // A by-value copy keeps provenance only when what was copied is a pointer or view.
                if (w.Type.IsArrayView || (ReceiverPointerLike(w.Type) && w.Type.ConstArraySize == 0)) continue;
                return std::nullopt;
            }
            const bool member = step.starts_with(".") || step.starts_with("->");
            const bool arrow = step.starts_with("->");
            if (member)
            {
                if (arrow || (w.Type.Pointer && w.Type.ConstArraySize == 0))
                {
                    if (!w.Type.Pointer) { w.Known = false; return w; }
                    w.Derefs++;
                    w.Type = ReceiverPointee(w.Type);
                }
                TypeAndValue field;
                if (w.Type.Pointer || !nativeStruct(w.Type.TypeName)
                    || !fieldOf(w.Type.TypeName, step.substr(arrow ? 2 : 1), field))
                {
                    w.Known = false;
                    return w;
                }
                w.Type = field;
                continue;
            }
            if (step == "[]" && w.Type.ConstArraySize > 0 && !w.Type.Pointer)
            {
                TypeAndValue e = w.Type;
                e.ConstArraySize = 0;
                e.Pointer = w.Type.ValuePointerDepth() > 0;
                e.PointerDepth = w.Type.ValuePointerDepth();
                e.ElemPointer = e.Pointer && e.PointerDepth >= 2;
                w.Type = e;
                continue;
            }
            if (!w.Type.Pointer && !w.Type.IsArrayView) { w.Known = false; return w; }
            w.Derefs++;
            w.Type = ReceiverPointee(w.Type);
        }
        return w;
    };
    /*
     * An argument keeps the receiver's const when the parameter it binds does. With codegen's
     * choice there is one candidate; otherwise every viable overload must keep it (fail closed).
     */
    auto keepsConst = [&](const std::vector<const FunctionSymbol*>& candidates, bool method, size_t argIndex,
                          size_t arity, bool pointerRelevant, bool aliasRelevant) {
        bool viable = false;
        for (const auto* sym : candidates)
        {
            const size_t base = method ? 1 : 0;
            if (sym->Parameters.size() - base < arity && !sym->Variadic) continue;
            viable = true;
            const size_t index = argIndex + base;
            if (index >= sym->Parameters.size()) continue;
            const TypeAndValue& p = sym->Parameters[index];
            const bool pointerParam = p.Pointer || p.PointerDepth > 0 || p.IsArrayView;
            if (pointerParam && !p.IsAlias)
            {
                if (pointerRelevant && !ReceiverParamPointeeConst(p)) return false;
                continue;
            }
            if (p.IsAlias && !p.IsConstObject() && aliasRelevant) return false;
        }
        return viable;
    };

    // Cause: what the first mutation found writes, for the #10 wording ("n", "&n", "Set()").
    struct Node { bool Mutating = false; std::string Cause; std::vector<std::string> Deps, DepNames; };
    std::unordered_map<std::string, Node> nodes;
    std::vector<std::string> pending{ method.UniqueName };
    auto render = [](const ReceiverScanFacts& facts, const ReceiverPath& path) {
        std::string text = path.Result >= 0 && static_cast<size_t>(path.Result) < facts.Results.size()
            ? facts.Results[path.Result].Member + "()" : path.IsThis ? std::string("this") : path.Root;
        int derefs = 0;
        for (const auto& step : path.Steps)
        {
            if (step == "*") ++derefs;
            else if (step != "=") text += step;
        }
        return std::string(derefs, '*') + text;
    };
    auto calleeText = [](const FunctionSymbol& callee) {
        return (callee.SourceName.empty() ? callee.UniqueName : callee.SourceName) + "()";
    };
    auto depend = [&](Node& node, const FunctionSymbol& callee) {
        if (callee.IsCxx)
        {
            if (!callee.CxxConst) { node.Mutating = true; node.Cause = calleeText(callee); }
            return;
        }
        if (callee.IsExplicitConstMethod()) return;
        consulted(callee.UniqueName);
        if (auto memo = readOnlyMethodMemo_.find(callee.UniqueName); memo != readOnlyMethodMemo_.end())
        {
            if (!memo->second) { node.Mutating = true; node.Cause = calleeText(callee); }
            return;
        }
        if (receiverScanFacts_.count(callee.UniqueName) == 0)
        {
            if (callee.ConstMethodState != 1) { node.Mutating = true; node.Cause = calleeText(callee); }
            return;
        }
        node.Deps.push_back(callee.UniqueName);
        node.DepNames.push_back(calleeText(callee));
        if (nodes.count(callee.UniqueName) == 0) pending.push_back(callee.UniqueName);
    };
    while (!pending.empty())
    {
        const std::string name = pending.back();
        pending.pop_back();
        if (nodes.count(name) != 0) continue;
        Node& node = nodes[name];
        current = name;
        const ReceiverScanFacts& facts = receiverScanFacts_.at(name);
        const std::string& self = facts.StructName;
        for (const auto& write : facts.Writes)
            if (auto w = walk(name, facts, write.Target, 0); w.has_value() && w->Derefs <= 1)
            {
                node.Mutating = true;
                node.Cause = render(facts, write.Target);
                break;
            }
        if (node.Mutating) continue;
        for (const auto& escape : facts.Escapes)
        {
            auto w = walk(name, facts, escape.Source, 0);
            if (!w.has_value()) continue;
            const bool pointerRelevant = escape.AddressOf ? w->Derefs <= 1
                : w->Derefs <= 0 && (!w->Known || ReceiverPointerLike(w->Type));
            const bool aliasRelevant = !escape.AddressOf && w->Derefs <= 1;
            if (escape.Kind == 0)
            {
                if (escape.AliasBind ? aliasRelevant : pointerRelevant) node.Mutating = true;
            }
            else
            {
                // Unresolvable callee: only a definite pointer into the receiver counts.
                const bool definite = escape.AddressOf ? w->Derefs <= 1
                    : (w->Known || w->Undecided) && w->Derefs <= 0
                        && (w->Undecided || ReceiverPointerLike(w->Type));
                std::vector<const FunctionSymbol*> candidates;
                bool method = false;
                bool resolved = escape.Kind != 3;
                const FunctionSymbol* callee = escape.Kind != 3 ? chosen(name, escape.Site) : nullptr;
                if (callee != nullptr && !callee->IsCxx)
                {
                    candidates.push_back(callee);
                    method = IsNativeReceiverMethod(*callee);
                }
                else if (escape.Kind == 1)
                {
                    TypeAndValue field;
                    if (fieldOf(self, escape.Callee, field)) resolved = false;
                    else if (candidates = methodsOf(self, escape.Callee, escape.Arity); !candidates.empty())
                        method = true;
                    else if (auto it = functionTable.find(escape.Callee); it != functionTable.end())
                        for (const auto& sym : it->second)
                            if (!IsNativeReceiverMethod(sym)) candidates.push_back(&sym);
                }
                else if (escape.Kind == 2)
                {
                    auto r = walk(name, facts, escape.CalleeReceiver, 0);
                    std::string typeName;
                    if (r.has_value() && r->Known && r->Type.PointerDepth <= 1 && !r->Type.ElemPointer)
                        typeName = r->Type.TypeName;
                    if (!r.has_value() && escape.CalleeReceiver.Result < 0 && !escape.CalleeReceiver.IsThis
                        && escape.CalleeReceiver.Steps.empty())
                    {
                        // Not a field: a namespace-qualified free function (`os.f(...)`).
                        if (auto it = functionTable.find(escape.CalleeReceiver.Root + "." + escape.Callee);
                            it != functionTable.end())
                            for (const auto& sym : it->second)
                                if (!IsNativeReceiverMethod(sym)) candidates.push_back(&sym);
                        resolved = !candidates.empty();
                    }
                    else if (typeName.empty() || !nativeStruct(typeName)) resolved = false;
                    else { candidates = methodsOf(typeName, escape.Callee, escape.Arity); method = true; }
                }
                if (!resolved || candidates.empty())
                    node.Mutating = definite;
                else if ((pointerRelevant || aliasRelevant)
                    && !keepsConst(candidates, method, escape.ArgIndex, escape.Arity, pointerRelevant, aliasRelevant))
                    node.Mutating = true;
            }
            if (node.Mutating)
            {
                node.Cause = (escape.AddressOf ? "&" : "") + render(facts, escape.Source);
                break;
            }
        }
        if (node.Mutating) continue;
        for (const auto& call : facts.Calls)
        {
            std::string typeName;
            if (call.Implicit)
            {
                TypeAndValue field;
                if (fieldOf(self, call.Member, field)) continue;
                typeName = self;
            }
            else
            {
                auto w = walk(name, facts, call.Receiver, 0);
                if (w.has_value() && w->Undecided)
                {
                    node.Mutating = true;
                    node.Cause = call.Member + "()";
                    break;
                }
                int derefs = 0;
                if (!w.has_value() || !w->Known || !callObject(*w, typeName, derefs)) continue;
                if (IsCxxRecord(typeName))
                {
                    if (CxxMemberIsOnlyNonConst(typeName, call.Member, call.Arity + 1))
                    {
                        node.Mutating = true;
                        node.Cause = call.Member + "()";
                    }
                    if (node.Mutating) break;
                    continue;
                }
                if (!nativeStruct(typeName)) continue;
            }
            if (const auto* callee = chosen(name, call.Site))
            {
                // Codegen's choice: a free function an implicit call resolved to is no dependency.
                if (IsNativeReceiverMethod(*callee)) depend(node, *callee);
            }
            else
                for (const auto* candidate : methodsOf(typeName, call.Member, call.Arity))
                    depend(node, *candidate);
            if (node.Mutating) break;
        }
    }
    // Greatest fixed point: everything starts read-only unless a direct cause was found; a
    // node depending on a mutating node turns mutating until nothing changes.
    for (bool changed = true; changed;)
    {
        changed = false;
        for (auto& [name, node] : nodes)
        {
            if (node.Mutating) continue;
            for (size_t d = 0; d < node.Deps.size(); ++d)
                if (auto it = nodes.find(node.Deps[d]); it != nodes.end() && it->second.Mutating)
                {
                    node.Mutating = true;
                    node.Cause = node.DepNames[d];
                    changed = true;
                    break;
                }
        }
    }
    for (const auto& [name, node] : nodes)
    {
        readOnlyMethodMemo_[name] = !node.Mutating;
        if (node.Mutating) readOnlyCauseMemo_[name] = node.Cause;
    }
    return readOnlyMethodMemo_[method.UniqueName];
}

void LLVMBackend::ResolveConstMethodStates()
{
    for (auto& [key, overloads] : functionTable)
        for (auto& sym : overloads)
            if (receiverScanFacts_.count(sym.UniqueName) != 0)
                sym.ConstMethodState = IsReadOnlyMethod(sym) ? 1 : 2;
}

// Const as the receiver is written: an explicit cast decides whatever the pointer was read from
// (`((S*)p)->bump()`), and a path spelled from `m` stays mutable beside `alias const S rc = m;`,
// which shares its storage. nullopt: the storage decides.
std::optional<bool> LLVMBackend::ReceiverConstAsSpelled(const NamedVariable& self, const llvm::Value* address) const
{
    using Kind = ConstWriteCause::CauseKind;
    for (const llvm::Value* step = address; step != nullptr;)
    {
        if (auto* inst = llvm::dyn_cast<llvm::Instruction>(step);
            inst != nullptr && inst->getMetadata("cflat.const.cast") != nullptr)
        {
            std::string name;
            return (ValueConstLevels(inst, name) & 1u) != 0;
        }
        auto* gep = llvm::dyn_cast<llvm::GEPOperator>(step);
        if (gep == nullptr) break;
        // A const field between the receiver and the cast keeps the receiver const.
        if (FindConstWriteCause(step).Kind == Kind::Field
            && FindConstWriteCause(gep->getPointerOperand()).Kind != Kind::Field)
            return std::nullopt;
        step = gep->getPointerOperand();
    }
    const ConstWriteCause cause = FindConstWriteCause(address);
    if (cause.Kind != Kind::Object) return std::nullopt;
    std::string_view spelled;
    for (const std::string* name : { &self.FieldPathText.get(), &self.CallerName.get(), &self.TypeAndValue.VariableName,
                                     &self.ConstReceiverText.get() })
        if (!name->empty()) { spelled = *name; break; }
    spelled = spelled.substr(0, spelled.find_first_of(".[?-"));
    if (spelled.empty()) return std::nullopt;
    const auto mutableOwner = [&](const NamedVariable& nv) {
        // A mutable alias counts too: one to a const object is refused at its declaration.
        return nv.Storage == cause.Root.Storage && !nv.TypeAndValue.IsConstObject();
    };
    const std::string root(spelled);
    for (auto frame = stackNamedVariable.rbegin(); frame != stackNamedVariable.rend(); ++frame)
    {
        if (auto* it = frame->FindVisibleLocal(root))
            return mutableOwner((*it)) ? std::optional<bool>(false) : std::nullopt;
        if (auto* it = frame->FindVisibleArgument(root))
            return mutableOwner((*it)) ? std::optional<bool>(false) : std::nullopt;
    }
    if (auto it = globalNamedVariable.find(root);
        it != globalNamedVariable.end() && it->second == cause.Root.Storage)
        if (auto type = globalVariableTypes.find(root);
            type != globalVariableTypes.end() && !type->second.IsConstObject())
            return false;
    return std::nullopt;
}

bool LLVMBackend::ConstReceiverReason(const NamedVariable& self, std::string& object,
                                      std::string& reason) const
{
    using Kind = ConstWriteCause::CauseKind;
    ConstWriteCause cause;
    llvm::Value* address = nullptr;
    if (self.RarePtrs.get().ConstReceiverStorage != nullptr)
        address = self.RarePtrs.get().ConstReceiverStorage;
    else if (self.TypeAndValue.Pointer && self.Primary == nullptr && self.Storage != nullptr)
    {
        // A pointer receiver still in its slot: the slot's declared pointee decides.
        std::string name;
        if (const auto* declared = DeclaredConstSlot(self.Storage, name);
            declared != nullptr && ConstSlotPointeeIsConst(*declared))
        {
            cause.Kind = Kind::ThroughPointer;
            cause.Name = name;
        }
    }
    else
        address = self.TypeAndValue.Pointer || self.Storage == nullptr ? self.Primary : self.Storage;
    if (address != nullptr) cause = FindConstWriteCause(address);
    if (cause.Kind == Kind::None) return false;
    // A receiver that is itself a const alias carries the bit in its own type.
    if ((self.TypeAndValue.ConstMask & 1u) == 0 && ReceiverConstAsSpelled(self, address) == std::optional<bool>(false))
        return false;
    // The implicit `this` of a const member function: its slot is named `S__`.
    if (cause.Kind == Kind::ThroughPointer && cause.Name.ends_with("__")) cause.Name = "this";
    // First spelled name; the implicit `this` slot (`S__`) names nothing the user wrote.
    object.clear();
    for (const std::string* name : { &self.FieldPathText.get(), &self.CallerName.get(), &self.TypeAndValue.VariableName })
        if (!name->empty() && !name->ends_with("__")) { object = *name; break; }
    if (object.empty()) object = cause.Kind == Kind::Object ? cause.Root.Name : cause.Name;
    if (cause.Kind == Kind::Field)
        reason = std::format("field '{}' is const", cause.Name);
    else if (cause.Kind == Kind::ThroughPointer)
        reason = std::format("it is reached through a pointer to const ('{}')", cause.Name);
    else if (cause.Root.Storage == address || object == cause.Root.Name)
        reason = "it is declared const";
    else
        reason = std::format("'{}' is const", cause.Root.Name);
    return true;
}

// C++ const of the object `self` names: a const object, a subobject of one, or `*p` of a
// `const T*` (a const method's `this`). A pointer read out of const storage does not add const.
bool LLVMBackend::NamesConstObject(const NamedVariable& self) const
{
    if ((self.TypeAndValue.ConstMask & 1u) != 0) return true;
    const llvm::Value* address = self.RarePtrs.get().ConstReceiverStorage;
    if (address == nullptr)
        address = self.TypeAndValue.Pointer ? self.Primary : self.Storage;
    if (address == nullptr && !self.TypeAndValue.Pointer)
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(self.Primary))
            address = load->getPointerOperand();
    if (address == nullptr || !address->getType()->isPointerTy()) return false;
    if (auto spelled = ReceiverConstAsSpelled(self, address)) return *spelled;
    const llvm::Value* base = address;
    while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
        base = gep->getPointerOperand();
    // A pointer held in const storage: only its declared pointee decides (`S* p` stays mutable).
    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(base))
        if (FindConstWriteCause(load->getPointerOperand()).Kind != ConstWriteCause::CauseKind::None)
        {
            std::string name;
            if (const auto* declared = DeclaredConstSlot(load->getPointerOperand(), name))
                return ConstSlotPointeeIsConst(*declared);
        }
    return FindConstWriteCause(address).Kind != ConstWriteCause::CauseKind::None;
}

void LLVMBackend::RefuseConstReceiverMethodCall(const FunctionSymbol& method, const NamedVariable& self,
                                                const std::string& functionName, const std::string& receiverText)
{
    std::string object, reason;
    if (!ConstReceiverReason(self, object, reason)) return;
    if (!receiverText.empty() && self.FieldPathText.empty() && self.CallerName.empty()
        && self.TypeAndValue.VariableName.empty() && (self.TypeAndValue.ConstMask & 1u) == 0)
    {
        NamedVariable spelled = self;
        spelled.CallerName = receiverText;
        if (!ConstReceiverReason(spelled, object, reason)) return;
    }
    // The spelled receiver names an implicit-this field ('w') that the value itself cannot.
    if (!receiverText.empty()) object = receiverText;
    const std::string member = method.SourceName.empty() ? functionName : method.SourceName;
    PendingConstReceiverCall entry;
    entry.Callee = method;
    entry.Message = std::format(
        "cannot call non-const member '{}' on '{}': {}, so it is read-only and only a const "
        "member function may be called on it. {}", member, object, reason,
        std::format("'{}' is not read-only: its body writes the object, or calls a member that does.",
                    member));
    entry.File = sourceFileName;
    entry.Line = currentLine;
    entry.Column = currentColumn;
    // Owned by the scoped / bare expect_error armed here; the file-scope one is module level.
    if (!expectedError.empty() && expectedError != fileScopeExpectedError_) entry.Owner = activeExpectScope_;
    pendingConstReceiverCalls_.push_back(std::move(entry));
}

void LLVMBackend::RecordConstInterfaceImplementer(const FunctionSymbol& impl, const std::string& structName,
                                                  const std::string& ifaceName, const std::string& member)
{
    if (impl.IsCxx || impl.IsExplicitConstMethod()) return;
    PendingConstReceiverCall entry;
    entry.Callee = impl;
    entry.Message = std::format("'{}.{}' implements const interface method '{}.{}' but writes '",
        SpellType(*this, TypeAndValue{ .TypeName = structName }), member,
        SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), member);
    entry.AppendsCause = true;
    entry.File = sourceFileName;
    entry.Line = currentLine;
    entry.Column = currentColumn;
    // The implementing method's own definition, not wherever the class walk stands (a generic
    // interface instantiation leaves it at the interface template).
    if (auto it = receiverScanFacts_.find(impl.UniqueName); it != receiverScanFacts_.end() && it->second.Line != 0)
    {
        if (!it->second.File.empty()) entry.File = it->second.File;
        entry.Line = it->second.Line;
        entry.Column = it->second.Column;
    }
    if (!expectedError.empty() && expectedError != fileScopeExpectedError_) entry.Owner = activeExpectScope_;
    pendingConstReceiverCalls_.push_back(std::move(entry));
}

void LLVMBackend::RefuseConstInterfaceReceiverCall(const NamedVariable& receiver, const std::string& ifaceName,
                                                   const std::string& member,
                                                   const InterfaceMethod* matchingNonConst)
{
    std::string object, reason;
    if (!ConstReceiverReason(receiver, object, reason)) return;
    const std::string interfaceName = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
    std::string overloadDetail;
    if (matchingNonConst != nullptr)
    {
        std::string parameters;
        for (const auto& param : matchingNonConst->Parameters)
            parameters += (parameters.empty() ? "" : ", ") + SpellType(*this, param);
        overloadDetail = std::format(" The matching overload '{}.{}({})' is not declared const.",
            interfaceName, member, parameters);
    }
    LogError(std::format(
        "cannot call non-const member '{}' on '{}': {}, so it is read-only and only a const "
        "member function may be called on it. '{}.{}' is not declared const in the interface.",
        member, object, reason, interfaceName, member) + overloadDetail);
}

// The #8 / #10 text of a pending entry; #10 names what the implementer's body writes.
static std::string PendingConstMessage(const LLVMBackend::PendingConstReceiverCall& entry,
    const std::unordered_map<std::string, std::string>& causes)
{
    if (!entry.AppendsCause) return entry.Message;
    auto it = causes.find(entry.Callee.UniqueName);
    return entry.Message + (it == causes.end() ? std::string("the object") : it->second) + "'";
}

bool LLVMBackend::DeferExpectationVerdict()
{
    const size_t scope = activeExpectScope_;
    if (scope == 0 || expectedError.empty()
        || (std::none_of(pendingConstReceiverCalls_.begin(), pendingConstReceiverCalls_.end(),
                         [&](const auto& e) { return e.Owner == scope; })
            && std::none_of(thisClosureCopySites_.begin(), thisClosureCopySites_.end(),
                            [&](const auto& e) { return e.Owner == scope; })
            && std::none_of(owningLocalBorrowingHelperArgs_.begin(), owningLocalBorrowingHelperArgs_.end(),
                            [&](const auto& e) { return e.Owner == scope; })
            && std::none_of(deferredRawPointerCalleeStores_.begin(),
                            deferredRawPointerCalleeStores_.end(),
                            [&](const auto& e) { return e.Owner == scope && e.Refuse; })
            && std::none_of(deferredFunctionPointerTargetCalls_.begin(),
                            deferredFunctionPointerTargetCalls_.end(),
                            [&](const auto& e) { return e.Owner == scope; })
            && std::none_of(deferredPtrDiffElements_.begin(), deferredPtrDiffElements_.end(),
                            [&](const auto& e) { return e.Owner == scope; })))
        return false;
    deferredExpectations_.push_back(activeExpectPosition_);
    RestoreExpectScope(scope);
    return true;
}

void LLVMBackend::ResolveDeferredExpectationVerdicts(bool aborted)
{
    if (!aborted) ResolveRawPointerCalleeStoreVerdicts();
    std::vector<PendingConstReceiverCall> constCalls;
    constCalls.swap(pendingConstReceiverCalls_);
    std::vector<OwningLocalBorrowingHelperArg> helperCalls;
    helperCalls.swap(owningLocalBorrowingHelperArgs_);
    rawPointerStores_.reset();
    std::vector<ThisClosureCopySite> closureSites;
    closureSites.swap(thisClosureCopySites_);
    std::vector<DeferredFunctionPointerTargetCall> functionPointerCalls;
    functionPointerCalls.swap(deferredFunctionPointerTargetCalls_);
    std::vector<DeferredExpectation> expectations;
    expectations.swap(deferredExpectations_);

    std::unordered_set<size_t> deferredScopes;
    for (const auto& expectation : expectations) deferredScopes.insert(expectation.Scope);

    enum class Kind { ConstReceiver, Helper, Closure, RawStore, FunctionPointer, PtrDiff };
    struct Candidate
    {
        Kind Type;
        size_t Index;
        std::string File;
        size_t Line;
        size_t Column;
    };
    std::unordered_map<const llvm::Function*, std::unique_ptr<llvm::DominatorTree>> dominatorTrees;
    auto reportExpected = [&](const std::string& expected, const std::string& file,
                              size_t line, size_t column, const auto& report)
    {
        expectedError = expected;
        expectedErrorScopeDepth = SIZE_MAX;
        activeExpectScope_ = 0;
        try
        {
            ReportingFileScope fileScope(this, file, line, column);
            report();
        }
        catch (const ExpectedErrorReceived&) {}
        catch (...)
        {
            RestoreFileScopeExpectedError();
            throw;
        }
        RestoreFileScopeExpectedError();
    };

    bool deferredPtrDiffFailures = false;
    for (const auto& expectation : expectations)
    {
        std::vector<Candidate> candidates;
        std::set<std::tuple<std::string, size_t, size_t>> ptrDiffSites;
        for (size_t i = 0; i < constCalls.size(); ++i)
            if (constCalls[i].Owner == expectation.Scope)
                candidates.push_back({ Kind::ConstReceiver, i, constCalls[i].File,
                    constCalls[i].Line, constCalls[i].Column });
        for (size_t i = 0; i < helperCalls.size(); ++i)
            if (helperCalls[i].Owner == expectation.Scope)
                candidates.push_back({ Kind::Helper, i, helperCalls[i].File,
                    helperCalls[i].Line, helperCalls[i].Column });
        for (size_t i = 0; i < closureSites.size(); ++i)
            if (closureSites[i].Owner == expectation.Scope)
                candidates.push_back({ Kind::Closure, i, closureSites[i].File,
                    closureSites[i].Line, closureSites[i].Column });
        // By-value owner pointers into a CFlat parameter whose store is proven once the IR is final.
        for (size_t i = 0; i < deferredRawPointerCalleeStores_.size() && !aborted; ++i)
        {
            const auto& entry = deferredRawPointerCalleeStores_[i];
            if (entry.Owner == expectation.Scope && entry.Refuse
                && entry.Verdict == RawPointerStoreVerdict::Stores)
                candidates.push_back({ Kind::RawStore, i, entry.File, entry.Line, entry.Column });
        }
        for (size_t i = 0; i < functionPointerCalls.size(); ++i)
        {
            const auto& entry = functionPointerCalls[i];
            if (entry.Owner == expectation.Scope && entry.Refuse)
                candidates.push_back({ Kind::FunctionPointer, i, entry.File, entry.Line, entry.Column });
        }
        if (!aborted)
            for (size_t i = 0; i < deferredPtrDiffElements_.size(); ++i)
            {
                const auto& entry = deferredPtrDiffElements_[i];
                if (entry.Owner == expectation.Scope && DeferredPtrDiffElementHasNoSize(entry)
                    && ptrDiffSites.emplace(entry.File, entry.Line, entry.Column).second)
                    candidates.push_back({ Kind::PtrDiff, i, entry.File, entry.Line, entry.Column });
            }
        std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
        {
            if (a.File != b.File) return a.File < b.File;
            if (a.Line != b.Line) return a.Line < b.Line;
            if (a.Column != b.Column) return a.Column < b.Column;
            return static_cast<int>(a.Type) < static_cast<int>(b.Type);
        });

        bool answered = false;
        bool undecided = false;
        for (const auto& candidate : candidates)
        {
            if (candidate.Type == Kind::PtrDiff)
            {
                const auto& entry = deferredPtrDiffElements_[candidate.Index];
                const bool previousBatchMode = batchMode_;
                const bool previousSuppressFileScopeMatch = suppressFileScopeExpectationMatch_;
                batchMode_ = true;
                suppressFileScopeExpectationMatch_ = true;
                try
                {
                    reportExpected(expectation.Expected, entry.File, entry.Line, entry.Column, [&]()
                    {
                        LogError("pointer difference: the element type has no size, "
                                 "so there is no element count to divide by. Cast both "
                                 "pointers to a typed pointer first.");
                    });
                }
                catch (const CompilerAbortException&)
                {
                    deferredPtrDiffFailures = true;
                }
                catch (...)
                {
                    batchMode_ = previousBatchMode;
                    suppressFileScopeExpectationMatch_ = previousSuppressFileScopeMatch;
                    throw;
                }
                batchMode_ = previousBatchMode;
                suppressFileScopeExpectationMatch_ = previousSuppressFileScopeMatch;
                answered = true;
                continue;
            }
            if (answered) continue;
            if (candidate.Type == Kind::ConstReceiver)
            {
                const auto& entry = constCalls[candidate.Index];
                if (aborted) { readOnlyMethodMemo_.clear(); receiverFallbackConsults_ = 0; }
                if (IsReadOnlyMethod(entry.Callee)) continue;
                if (aborted && receiverFallbackConsults_ != 0) { undecided = true; continue; }
                reportExpected(expectation.Expected, entry.File, entry.Line, entry.Column, [&]()
                {
                    LogError(PendingConstMessage(entry, readOnlyCauseMemo_));
                });
                answered = true;
            }
            else if (candidate.Type == Kind::Helper)
            {
                const auto& entry = helperCalls[candidate.Index];
                const llvm::DominatorTree* dominatorTree = nullptr;
                if (entry.IndirectTarget != nullptr)
                {
                    auto& tree = dominatorTrees[entry.IndirectCaller];
                    if (!tree)
                        tree = std::make_unique<llvm::DominatorTree>(
                            *const_cast<llvm::Function*>(entry.IndirectCaller));
                    dominatorTree = tree.get();
                }
                if (!OwningLocalBorrowingHelperRefuses(entry, dominatorTree)) continue;
                reportExpected(expectation.Expected, entry.File, entry.Line, entry.Column, [&]()
                {
                    ReportOwningLocalBorrowingHelperRefusal(entry);
                });
                answered = true;
            }
            else if (candidate.Type == Kind::RawStore)
            {
                const auto& entry = deferredRawPointerCalleeStores_[candidate.Index];
                reportExpected(expectation.Expected, entry.File, entry.Line, entry.Column, [&]()
                {
                    LogError(DeferredCalleeStoreMessage(entry));
                });
                answered = true;
            }
            else if (candidate.Type == Kind::FunctionPointer)
            {
                const auto& entry = functionPointerCalls[candidate.Index];
                reportExpected(expectation.Expected, entry.File, entry.Line, entry.Column, [&]()
                {
                    LogError("cannot pass an owning statement temporary to a callee whose retention "
                             "cannot be proven; bind the temporary to a local or move it into an "
                             "owning sink first");
                });
                answered = true;
            }
            else
            {
                const auto& site = closureSites[candidate.Index];
                if (!ThisClosureSiteRefused(site)) continue;
                reportExpected(expectation.Expected, site.File, site.Line, site.Column, [&]()
                {
                    ReportThisClosureCopySite(site);
                });
                answered = true;
            }
        }
        if (answered) continue;

        ReportingFileScope fileScope(this, expectation.File, expectation.Line, expectation.Column);
        if (undecided)
            std::cout << std::format("FAIL: expected error '{}' could not be decided: the compile stopped before every called body was emitted\n", expectation.Expected);
        else
            std::cout << std::format("FAIL: expected error '{}' did not occur\n", expectation.Expected);
        if (diagnosticSink_)
            throw CompilerAbortException{ "expected error did not occur", sourceFileName, currentLine, currentColumn };
        FailCompilation("expected error did not occur");
    }

    if (aborted) return;
    std::erase_if(deferredPtrDiffElements_,
                  [&](const auto& e) { return deferredScopes.contains(e.Owner); });
    for (auto& entry : constCalls)
        if (!deferredScopes.contains(entry.Owner)) pendingConstReceiverCalls_.push_back(std::move(entry));
    for (auto& entry : helperCalls)
        if (!deferredScopes.contains(entry.Owner)) owningLocalBorrowingHelperArgs_.push_back(std::move(entry));
    for (auto& site : closureSites)
        if (!deferredScopes.contains(site.Owner)) PushThisClosureCopySite(std::move(site));
    std::erase_if(deferredRawPointerCalleeStores_,
                  [&](const auto& e) { return deferredScopes.contains(e.Owner); });
    for (const auto& entry : functionPointerCalls)
        if (deferredScopes.count(entry.Owner) == 0)
            deferredFunctionPointerTargetCalls_.push_back(entry);
    if (deferredPtrDiffFailures)
        FailCompilation("pointer difference: the element type has no size");
}

// `aborted`: an expected error ended the walk early. Only the deferred expectations are settled
// (never dropped); a refusal that needed the no-body fallback cannot answer one.
void LLVMBackend::ResolvePendingConstReceiverCalls(bool aborted)
{
    if (!aborted) ResolveRawPointerCalleeStoreVerdicts();
    std::vector<PendingConstReceiverCall> pending;
    pending.swap(pendingConstReceiverCalls_);
    std::vector<DeferredFunctionPointerTargetCall> functionPointerCalls;
    functionPointerCalls.swap(deferredFunctionPointerTargetCalls_);
    std::vector<DeferredExpectation> expectations;
    expectations.swap(deferredExpectations_);
    // Deferred expectations first, in source order: each is answered by the first refusal it
    // owns (matched: PASS; another message: the usual mismatch), or did not occur.
    for (const auto& expectation : expectations)
    {
        bool answered = false;
        bool undecided = false;
        for (const auto& entry : pending)
        {
            if (entry.Owner != expectation.Scope) continue;
            if (aborted) { readOnlyMethodMemo_.clear(); receiverFallbackConsults_ = 0; }
            if (IsReadOnlyMethod(entry.Callee)) continue;
            if (aborted && receiverFallbackConsults_ != 0) { undecided = true; continue; }
            expectedError = expectation.Expected;
            expectedErrorScopeDepth = SIZE_MAX;
            activeExpectScope_ = 0;
            try
            {
                ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
                LogError(PendingConstMessage(entry, readOnlyCauseMemo_));
            }
            catch (const ExpectedErrorReceived&) {}
            RestoreFileScopeExpectedError();
            answered = true;
            break;
        }
        // T407 copy sites owned by the scope, once every constructor body is known.
        for (const auto& site : thisClosureCopySites_)
        {
            if (answered) break;
            if (site.Owner != expectation.Scope || !ThisClosureSiteRefused(site)) continue;
            expectedError = expectation.Expected;
            expectedErrorScopeDepth = SIZE_MAX;
            activeExpectScope_ = 0;
            try { ReportThisClosureCopySite(site); }
            catch (const ExpectedErrorReceived&) {}
            RestoreFileScopeExpectedError();
            answered = true;
        }
        // By-value owner pointers into a CFlat parameter whose store is proven once the IR is final.
        for (const auto& entry : deferredRawPointerCalleeStores_)
        {
            if (answered) break;
            if (entry.Owner != expectation.Scope || aborted || !entry.Refuse
                || entry.Verdict != RawPointerStoreVerdict::Stores)
                continue;
            expectedError = expectation.Expected;
            expectedErrorScopeDepth = SIZE_MAX;
            activeExpectScope_ = 0;
            try
            {
                ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
                LogError(DeferredCalleeStoreMessage(entry));
            }
            catch (const ExpectedErrorReceived&) {}
            RestoreFileScopeExpectedError();
            answered = true;
        }
        if (answered) continue;
        ReportingFileScope fileScope(this, expectation.File, expectation.Line, expectation.Column);
        if (undecided)
            std::cout << std::format("FAIL: expected error '{}' could not be decided: the compile stopped before every called body was emitted\n", expectation.Expected);
        else
            std::cout << std::format("FAIL: expected error '{}' did not occur\n", expectation.Expected);
        if (diagnosticSink_)
            throw CompilerAbortException{ "expected error did not occur", sourceFileName, currentLine, currentColumn };
        FailCompilation("expected error did not occur");
    }
    if (aborted) return;
    // Module level (and any owner that neither caught nor deferred), in call order; LogError
    // ends the compile (or answers the file-scope expectation) at the first refusal.
    std::unordered_set<size_t> deferredScopes;
    for (const auto& expectation : expectations) deferredScopes.insert(expectation.Scope);
    for (const auto& entry : pending)
    {
        if (deferredScopes.count(entry.Owner) != 0 || IsReadOnlyMethod(entry.Callee)) continue;
        ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
        LogError(PendingConstMessage(entry, readOnlyCauseMemo_));
    }
    // Module-level stored-to parameters (the record's Owner is no expect_error scope).
    std::vector<DeferredRawPointerCalleeStore> rawEntries;
    rawEntries.swap(deferredRawPointerCalleeStores_);
    for (const auto& entry : rawEntries)
    {
        if (deferredScopes.count(entry.Owner) != 0 || !entry.Refuse
            || entry.Verdict != RawPointerStoreVerdict::Stores)
            continue;
        ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
        LogError(DeferredCalleeStoreMessage(entry));
    }
    for (const auto& entry : functionPointerCalls)
    {
        if (deferredScopes.count(entry.Owner) != 0 || !entry.Refuse) continue;
        ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
        LogError("cannot pass an owning statement temporary to a callee whose retention "
                 "cannot be proven; bind the temporary to a local or move it into an "
                 "owning sink first");
    }
    std::vector<ThisClosureCopySite> sites;
    sites.swap(thisClosureCopySites_);
    for (const auto& site : sites)
        if (deferredScopes.count(site.Owner) == 0 && ThisClosureSiteRefused(site))
            ReportThisClosureCopySite(site);
}
