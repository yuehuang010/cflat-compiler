#include "CxxIncrementalGroup.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/ASTMutationListener.h"
#include "clang/AST/Attr.h"
#include "clang/AST/CXXInheritance.h"
#include "clang/AST/Mangle.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclContextInternals.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticSema.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/Token.h"
#include "clang/Options/Options.h"
#include "clang/Parse/Parser.h"
#include "clang/Sema/Sema.h"
#include "clang/Sema/TemplateInstCallback.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/IR/Module.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <format>
#include <iostream>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace
{
    // The complete-object linkage symbol, the key the extractor stores a constructor under.
    std::string ConstructorLinkageSymbol(const clang::CXXConstructorDecl* ctor)
    {
        clang::ASTContext& context = ctor->getASTContext();
        std::unique_ptr<clang::MangleContext> mangle(context.createMangleContext());
        std::string symbol;
        llvm::raw_string_ostream out(symbol);
        mangle->mangleName(clang::GlobalDecl(ctor, clang::Ctor_Complete), out);
        out.flush();
        return symbol;
    }

    /*
     * Sema marks an instantiation whose body failed invalid, and constructor overload resolution
     * skips invalid constructors (SemaInit): a later `T(args)` in this incremental TU would then
     * silently pick another one, and a trait (is_constructible) would answer for the sibling. A
     * single C++ TU ranks a declared constructor whether or not its body compiles, so make the
     * constructor valid again with an empty body. Its poison entry refuses whatever selects it.
     */
    bool RevalidateFailedConstructor(const clang::FunctionDecl* function)
    {
        auto* ctor = const_cast<clang::CXXConstructorDecl*>(
            llvm::dyn_cast_or_null<clang::CXXConstructorDecl>(function));
        if (ctor == nullptr || !ctor->isInvalidDecl()) return false;
        clang::ASTContext& context = ctor->getASTContext();
        // Emptied body and initializers keep CodeGen off the error nodes once a chunk selects
        // it (a failed mem-initializer crashes EmitCtorPrologue); poisoning refuses reaching it.
        if (ctor->doesThisDeclarationHaveABody())
            ctor->setBody(clang::CompoundStmt::CreateEmpty(context, /*NumStmts*/ 0,
                                                           /*HasFPFeatures*/ false));
        ctor->setNumCtorInitializers(0);
        ctor->setInvalidDecl(false);
        return true;
    }

    // First poisoned constructor a `__cflat_` helper body constructs, with its cause.
    struct ConstructedWalk : clang::RecursiveASTVisitor<ConstructedWalk>
    {
        std::vector<const clang::CXXConstructorDecl*> found;
        bool shouldVisitImplicitCode() const { return true; }
        bool VisitCXXConstructExpr(clang::CXXConstructExpr* e)
        {
            if (e->getConstructor() != nullptr) found.push_back(e->getConstructor());
            return true;
        }
        // An inheriting constructor calls its base through this node, not a CXXConstructExpr.
        bool VisitCXXInheritedCtorInitExpr(clang::CXXInheritedCtorInitExpr* e)
        {
            if (e->getConstructor() != nullptr) found.push_back(e->getConstructor());
            return true;
        }
    };

    std::string BodyVerdictKey(const clang::FunctionDecl* function)
    {
        std::string key = function->getQualifiedNameAsString() + "|"
            + function->getType().getCanonicalType().getAsString();
        if (const auto* args = function->getTemplateSpecializationArgs())
        {
            llvm::raw_string_ostream out(key);
            const auto& policy = function->getASTContext().getPrintingPolicy();
            for (const auto& arg : args->asArray())
            {
                out << '|';
                arg.print(policy, out, true);
            }
        }
        return key;
    }

    /*
     * A failed Parse erases every TU lookup entry whose visible declaration the failed chunk
     * made. A chunk that reopens a namespace replaces the earlier redeclaration there, so the
     * whole namespace (and every type an earlier chunk declared in it) would drop out of name
     * lookup. Snapshot the visible namespaces first; restore the ones the failure erased.
     */
    std::vector<clang::NamespaceDecl*> VisibleTopLevelNamespaces(clang::ASTContext& context)
    {
        std::vector<clang::NamespaceDecl*> out;
        clang::DeclContext* tu = context.getTranslationUnitDecl()->getPrimaryContext();
        if (clang::StoredDeclsMap* map = tu->getLookupPtr())
            for (auto& entry : *map)
                for (clang::NamedDecl* decl : entry.second.getLookupResult())
                    if (auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(decl))
                        out.push_back(ns);
        return out;
    }

    void RestoreTopLevelNamespaces(clang::ASTContext& context,
                                   const std::vector<clang::NamespaceDecl*>& saved)
    {
        clang::DeclContext* tu = context.getTranslationUnitDecl()->getPrimaryContext();
        for (clang::NamespaceDecl* ns : saved)
            if (tu->lookup(ns->getDeclName()).empty()) tu->makeDeclVisibleInContext(ns);
    }

    /*
     * The interpreter is used only to parse and emit bitcode; nothing it produces is ever run.
     * Clang's default executor is an in-process LLJIT for the TU's triple, which under a cross
     * `-p` target JITs foreign-architecture code (the runtime prelude and the LLJIT at-exit thunk)
     * and calls into it from interpreter teardown. This executor accepts every module and runs
     * nothing, so no triple ever reaches ORC.
     */
    class ParseOnlyExecutor : public clang::IncrementalExecutor
    {
    public:
        llvm::Error addModule(clang::PartialTranslationUnit&) override { return llvm::Error::success(); }
        llvm::Error removeModule(clang::PartialTranslationUnit&) override { return llvm::Error::success(); }
        llvm::Error runCtors() const override { return llvm::Error::success(); }
        llvm::Error cleanUp() override { return llvm::Error::success(); }
        llvm::Expected<llvm::orc::ExecutorAddr> getSymbolAddress(llvm::StringRef name,
                                                                 SymbolNameKind) const override
        {
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                "cflat C++ interpreter does not execute code: no address for '" + name.str() + "'");
        }
        llvm::Error LoadDynamicLibrary(const char* name) override
        {
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                "cflat C++ interpreter does not execute code: cannot load '" + std::string(name) + "'");
        }
    };

    const clang::CXXRecordDecl* IncompleteCflatRecordIn(
        llvm::ArrayRef<clang::TemplateArgument> args, unsigned depth);

    bool InCflatUserNamespace(const clang::Decl* decl)
    {
        for (const clang::DeclContext* scope = decl->getDeclContext(); scope != nullptr;
             scope = scope->getParent())
            if (const auto* ns = llvm::dyn_cast<clang::NamespaceDecl>(scope))
                if (ns->getName() == "__cflat_user") return true;
        return false;
    }

    clang::QualType StripIndirection(clang::QualType type)
    {
        while (!type.isNull())
        {
            type = type.getCanonicalType();
            if (type->isPointerType() || type->isReferenceType()
                || type->isMemberPointerType())
                type = type->getPointeeType();
            else if (const clang::ArrayType* array = type->getAsArrayTypeUnsafe())
                type = array->getElementType();
            else
                break;
        }
        return type;
    }

    // A not-yet-defined CFlat record named by TYPE, directly or through template arguments.
    const clang::CXXRecordDecl* IncompleteCflatRecord(clang::QualType type, unsigned depth)
    {
        type = StripIndirection(type);
        if (type.isNull() || depth > 8) return nullptr;
        const clang::CXXRecordDecl* record = type->getAsCXXRecordDecl();
        if (record == nullptr) return nullptr;
        if (const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record))
            if (const clang::CXXRecordDecl* found =
                    IncompleteCflatRecordIn(spec->getTemplateArgs().asArray(), depth + 1))
                return found;
        return !record->hasDefinition() && InCflatUserNamespace(record) ? record : nullptr;
    }

    const clang::CXXRecordDecl* IncompleteCflatRecordIn(
        llvm::ArrayRef<clang::TemplateArgument> args, unsigned depth)
    {
        for (const clang::TemplateArgument& arg : args)
        {
            const clang::CXXRecordDecl* found = nullptr;
            if (arg.getKind() == clang::TemplateArgument::Type)
                found = IncompleteCflatRecord(arg.getAsType(), depth);
            else if (arg.getKind() == clang::TemplateArgument::Pack)
                found = IncompleteCflatRecordIn(arg.pack_elements(), depth);
            if (found != nullptr) return found;
        }
        return nullptr;
    }

    // The incomplete CFlat record under TYPE when TYPE's record was left invalid by it.
    const clang::CXXRecordDecl* InvalidOverIncompleteCflatRecord(clang::QualType type)
    {
        type = StripIndirection(type);
        if (type.isNull()) return nullptr;
        const clang::CXXRecordDecl* record = type->getAsCXXRecordDecl();
        if (record == nullptr || !record->isInvalidDecl()) return nullptr;
        return IncompleteCflatRecord(type, 0);
    }

    class CountingDiagnosticConsumer : public clang::DiagnosticConsumer
    {
    public:
        unsigned errors = 0;
        std::string firstError;
        std::string lastError;   // the newest error's text
        // firstError is a no-matching-call / no-viable-operator / invalid-operands error AT an input
        // line (the request's own expression), not inside a header or an instantiated body.
        bool firstErrorNoViableAtInput = false;
        // First error naming a not-yet-defined CFlat record: no retry can complete that record.
        std::string incompleteRecordError;
        std::string firstErrorLocation;
        std::set<std::pair<std::string, unsigned>> errorInputLocations;
        bool allErrorsInInput = true;
        // Some error names a type built over a not-yet-defined CFlat record.
        bool incompleteRecordInvolved = false;
        // Lines of the newest interpreter input buffer that an error or its notes point at.
        std::string blamedBuffer;
        std::set<unsigned> blamedLines;
        std::function<void()> onParseError;

        void HandleDiagnostic(clang::DiagnosticsEngine::Level level,
                              const clang::Diagnostic& info) override
        {
            if (level == clang::DiagnosticsEngine::Note)
            {
                if (!inErrorGroup) return;
                AppendGroupLine(info);
                // This note names the incomplete type's declaration, not the use that failed.
                // Dropping that declaration only turns the retry into an undeclared name.
                if (info.getID() != clang::diag::note_forward_declaration) Blame(info);
                RecordFailedInstantiation(info);
                return;
            }
            inErrorGroup = level >= clang::DiagnosticsEngine::Error;
            if (!inErrorGroup) return;
            if (info.getID() >= clang::diag::DIAG_START_PARSE
                && info.getID() < clang::diag::DIAG_START_AST && onParseError)
                onParseError();
            groupFunctions.clear();
            groupText.clear();
            llvm::SmallString<256> text;
            info.FormatDiagnostic(text);
            const std::string message = text.str().str();
            errorGroups.push_back({ std::string(), NoViableAtInput(info), std::string(), message,
                info.getID() == clang::diag::warn_cannot_pass_non_pod_arg_to_vararg
                    || info.getID() == clang::diag::warn_non_pod_vararg_with_format_string });
            {
                identities.push_back({ InnermostInstantiation(), ErrorLocation(info),
                                       message, false });
            }
            AppendGroupLine(info);
            ++errors;
            lastError = message;
            BlameError(info);
            Blame(info);
            for (unsigned i = 0; i < info.getNumArgs() && !incompleteRecordInvolved; ++i)
                if (info.getArgKind(i) == clang::DiagnosticsEngine::ak_qualtype)
                    incompleteRecordInvolved = InvalidOverIncompleteCflatRecord(
                        clang::QualType::getFromOpaquePtr(
                            reinterpret_cast<void*>(info.getRawArg(i)))) != nullptr;
            if (firstError.empty() || incompleteRecordError.empty())
            {
                llvm::SmallString<256> text;
                info.FormatDiagnostic(text);
                std::string message = text.str().str();
                if (incompleteRecordError.empty()
                    && message.find("incomplete type '__cflat_user::") != std::string::npos)
                    incompleteRecordError = message;
                if (firstError.empty())
                {
                    firstError = std::move(message);
                    firstErrorNoViableAtInput = errorGroups.back().noViableAtRequest;
                    if (info.getLocation().isValid() && info.hasSourceManager())
                    {
                        const clang::PresumedLoc presumed = info.getSourceManager().getPresumedLoc(
                            info.getSourceManager().getExpansionLoc(info.getLocation()));
                        if (presumed.isValid())
                            firstErrorLocation = std::format("{}:{}: {}", presumed.getFilename(),
                                                             presumed.getLine(), firstError);
                    }
                }
            }
        }

        // Unqualified names of members whose instantiation failed. Clang keeps such a member
        // as an invalid decl across the rollback, and a later use of it reaches CodeGen.
        std::set<std::string> failedMembers;
        std::vector<clang::FunctionDecl*> failedFunctions;
        // Every error with its notes, and per failed instantiation the lines of its own error
        // group, so a refusal can later be matched against the diagnostic that caused it.
        std::string allText;
        // allText split per error (each error with its notes), in report order.
        std::vector<CxxIncrementalGroup::DiagnosticGroup> errorGroups;
        std::unordered_map<const clang::FunctionDecl*, std::string>* causes = nullptr;
        // The instantiation stack an error is reported in, and LazyBodies::declKeys: per failed
        // instantiation, the FailureKeys of the error groups whose backtrace named it.
        clang::Sema* sema = nullptr;
        std::unordered_map<const clang::FunctionDecl*, std::vector<std::string>>* declKeys =
            nullptr;
        const std::string* failureScope = nullptr;

        /*
         * Fills errorGroups[i].key, and hands each group's key to the functions its backtrace
         * named. Mangling can report a diagnostic of its own, so this runs after the error was
         * handled, never inside HandleDiagnostic, and suppressed.
         */
        void FinalizeKeys()
        {
            for (size_t i = 0; i < identities.size() && i < errorGroups.size(); ++i)
            {
                Identity& identity = identities[i];
                if (identity.done) continue;
                identity.done = true;
                if (identity.entity == nullptr || identity.location.empty()) continue;
                const std::string mangled = MangledIdentity(identity.entity);
                if (mangled.empty()) continue;
                errorGroups[i].key = (failureScope != nullptr ? *failureScope : std::string())
                    + "\n" + identity.location + "\n" + mangled + "\n" + identity.error;
            }
            for (; pendingDeclKeys < namedFunctions.size(); ++pendingDeclKeys)
            {
                const auto& [function, group] = namedFunctions[pendingDeclKeys];
                if (declKeys == nullptr || group >= errorGroups.size()) continue;
                const std::string& key = errorGroups[group].key;
                if (key.empty()) continue;
                std::vector<std::string>& keys = (*declKeys)[function];
                if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
            }
        }
        // The FailureKeys of errorGroups[from, ...), finalizing them first.
        std::vector<std::string> KeysSince(size_t from)
        {
            FinalizeKeys();
            std::vector<std::string> keys;
            for (size_t i = from; i < errorGroups.size(); ++i)
                if (!errorGroups[i].key.empty()
                    && std::find(keys.begin(), keys.end(), errorGroups[i].key) == keys.end())
                    keys.push_back(errorGroups[i].key);
            return keys;
        }

    private:
        bool inErrorGroup = false;
        // Per error group: the innermost instantiation it was reported in (Sema's stack, not the
        // printed note), with the error's location and line; mangled by FinalizeKeys.
        struct Identity
        {
            const clang::Decl* entity = nullptr;
            std::string location;
            std::string error;
            bool done = false;
        };
        std::vector<Identity> identities;
        // (function, error group) for each backtrace note naming a failed instantiation.
        std::vector<std::pair<const clang::FunctionDecl*, size_t>> namedFunctions;
        size_t pendingDeclKeys = 0;
        std::unique_ptr<clang::MangleContext> mangler;

        const clang::Decl* InnermostInstantiation() const
        {
            if (sema == nullptr || sema->CodeSynthesisContexts.empty()) return nullptr;
            const auto& context = sema->CodeSynthesisContexts.back();
            if (context.Kind != clang::Sema::CodeSynthesisContext::TemplateInstantiation)
                return nullptr;
            const clang::Decl* entity = context.Entity;
            if (entity == nullptr || entity->isInvalidDecl()) return nullptr;
            if (llvm::isa<clang::FunctionDecl>(entity) || llvm::isa<clang::CXXRecordDecl>(entity)
                || llvm::isa<clang::VarDecl>(entity))
                return entity;
            return nullptr;
        }

        // Itanium name of the instantiation: local classes, closures and anonymous namespaces
        // mangle with their context, so two specializations that print alike stay apart.
        std::string MangledIdentity(const clang::Decl* entity)
        {
            if (const auto* context = llvm::dyn_cast<clang::DeclContext>(entity);
                context != nullptr && context->isDependentContext())
                return {};
            clang::ASTContext& ast = entity->getASTContext();
            if (mangler == nullptr) mangler.reset(ast.createMangleContext());
            clang::DiagnosticsEngine& engine = ast.getDiagnostics();
            const bool suppressed = engine.getSuppressAllDiagnostics();
            engine.setSuppressAllDiagnostics(true);
            std::string name;
            llvm::raw_string_ostream out(name);
            if (const auto* ctor = llvm::dyn_cast<clang::CXXConstructorDecl>(entity))
                mangler->mangleName(clang::GlobalDecl(ctor, clang::Ctor_Complete), out);
            else if (const auto* dtor = llvm::dyn_cast<clang::CXXDestructorDecl>(entity))
                mangler->mangleName(clang::GlobalDecl(dtor, clang::Dtor_Complete), out);
            else if (const auto* function = llvm::dyn_cast<clang::FunctionDecl>(entity))
            {
                if (mangler->shouldMangleDeclName(function))
                    mangler->mangleName(clang::GlobalDecl(function), out);
            }
            else if (const auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(entity))
                mangler->mangleCXXRTTIName(ast.getCanonicalTagType(record), out);
            else if (const auto* var = llvm::dyn_cast<clang::VarDecl>(entity))
            {
                if (mangler->shouldMangleDeclName(var))
                    mangler->mangleName(clang::GlobalDecl(var), out);
            }
            out.flush();
            engine.setSuppressAllDiagnostics(suppressed);
            if (name.empty()) return {};
            const char kind = llvm::isa<clang::FunctionDecl>(entity) ? 'F'
                : llvm::isa<clang::CXXRecordDecl>(entity) ? 'R' : 'V';
            return std::string(1, kind) + name;
        }

        // Real path of the error's file (an interpreter buffer keeps its name), line and column.
        static std::string ErrorLocation(const clang::Diagnostic& info)
        {
            if (!info.getLocation().isValid() || !info.hasSourceManager()) return {};
            const clang::SourceManager& sm = info.getSourceManager();
            const clang::SourceLocation at = sm.getExpansionLoc(info.getLocation());
            const clang::PresumedLoc presumed = sm.getPresumedLoc(at, /*UseLineDirectives=*/false);
            if (presumed.isInvalid()) return {};
            std::string file = presumed.getFilename();
            if (auto entry = sm.getFileEntryRefForID(sm.getFileID(at)))
            {
                if (const llvm::StringRef real = entry->getFileEntry().tryGetRealPathName();
                    !real.empty())
                    file = real.str();
                else
                {
                    llvm::SmallString<256> path(entry->getName());
                    llvm::sys::fs::make_absolute(path);
                    llvm::sys::path::remove_dots(path, /*remove_dot_dot=*/true);
                    file = path.str().str();
                }
            }
            return std::format("{}:{}:{}", file, presumed.getLine(), presumed.getColumn());
        }
        std::string groupText;
        std::vector<const clang::FunctionDecl*> groupFunctions;

        // A no-matching-call / no-viable-operator / invalid-operands error AT an input line.
        static bool NoViableAtInput(const clang::Diagnostic& info)
        {
            if ((info.getID() != clang::diag::err_ovl_no_viable_function_in_call
                 && info.getID() != clang::diag::err_ovl_no_viable_function_in_init
                 && info.getID() != clang::diag::err_ovl_no_viable_oper
                 && info.getID() != clang::diag::err_typecheck_invalid_operands)
                || !info.getLocation().isValid() || !info.hasSourceManager())
                return false;
            // Real buffer name, not a #line-presumed one: a header cannot pose as the request.
            const clang::PresumedLoc at = info.getSourceManager().getPresumedLoc(
                info.getSourceManager().getExpansionLoc(info.getLocation()),
                /*UseLineDirectives=*/false);
            return at.isValid() && std::string_view(at.getFilename()).starts_with("input_line_");
        }

        void AppendGroupLine(const clang::Diagnostic& info)
        {
            llvm::SmallString<256> text;
            info.FormatDiagnostic(text);
            const std::string line = text.str().str();
            if (groupText.size() < 65536)
                groupText += (groupText.empty() ? "" : "\n") + line;
            if (allText.size() < 65536)
            {
                allText += (allText.empty() ? "" : "\n") + line;
                if (!errorGroups.empty())
                    errorGroups.back().text += (errorGroups.back().text.empty() ? "" : "\n") + line;
            }
            if (causes != nullptr)
                for (const clang::FunctionDecl* function : groupFunctions)
                {
                    std::string& cause = (*causes)[function];
                    if (cause.size() < 65536) cause += "\n" + line;
                }
        }

        void RecordFailedInstantiation(const clang::Diagnostic& info)
        {
            llvm::SmallString<256> text;
            info.FormatDiagnostic(text);
            const std::string note = text.str().str();
            for (const char* lead : { "in instantiation of member function '",
                                      "in instantiation of function template specialization '" })
            {
                if (!note.starts_with(lead)) continue;
                // Only the instantiation chain failed; a "'g' declared here" note names a
                // callee that may be valid and must not be emptied.
                if (info.getNumArgs() > 0
                    && info.getArgKind(0) == clang::DiagnosticsEngine::ak_nameddecl)
                    if (auto* function = llvm::dyn_cast_or_null<clang::FunctionDecl>(
                            reinterpret_cast<clang::NamedDecl*>(info.getRawArg(0))))
                    {
                        failedFunctions.push_back(function);
                        groupFunctions.push_back(function);
                        if (!errorGroups.empty())
                            namedFunctions.emplace_back(function, errorGroups.size() - 1);
                        if (causes != nullptr)
                        {
                            std::string& cause = (*causes)[function];
                            cause += (cause.empty() ? "" : "\n") + groupText;
                        }
                    }
                const size_t begin = std::char_traits<char>::length(lead);
                const size_t end = note.find('\'', begin);
                if (end == std::string::npos) return;
                std::string name = note.substr(begin, end - begin);
                // Strip trailing template arguments, then take the last scope component.
                int depth = 0;
                size_t split = std::string::npos;
                for (size_t i = 0; i < name.size(); ++i)
                {
                    if (name[i] == '<' && !(i > 0 && name.compare(0, i, "operator") == 0)) ++depth;
                    else if (name[i] == '>' && depth > 0) --depth;
                    else if (depth == 0 && name.compare(i, 2, "::") == 0) split = i + 2;
                }
                if (split != std::string::npos) name = name.substr(split);
                const size_t args = name.find('<');
                if (args != std::string::npos && !name.starts_with("operator")) name.resize(args);
                if (!name.empty()) failedMembers.insert(name);
                return;
            }
        }

        void Blame(const clang::Diagnostic& info)
        {
            if (!info.getLocation().isValid() || !info.hasSourceManager()) return;
            const clang::SourceManager& sm = info.getSourceManager();
            const clang::SourceLocation loc = sm.getExpansionLoc(info.getLocation());
            const clang::PresumedLoc presumed = sm.getPresumedLoc(loc);
            if (presumed.isInvalid()) return;
            const std::string buffer = presumed.getFilename();
            if (!buffer.starts_with("input_line_")) return;
            if (buffer != blamedBuffer)
            {
                // Interpreter buffers are numbered; only the newest one is the failing chunk.
                if (!blamedBuffer.empty()
                    && std::strtoul(buffer.c_str() + 11, nullptr, 10)
                           < std::strtoul(blamedBuffer.c_str() + 11, nullptr, 10))
                    return;
                blamedBuffer = buffer;
                blamedLines.clear();
            }
            blamedLines.insert(presumed.getLine());
        }

        void BlameError(const clang::Diagnostic& info)
        {
            if (!info.getLocation().isValid() || !info.hasSourceManager())
            {
                allErrorsInInput = false;
                return;
            }
            const clang::SourceManager& sm = info.getSourceManager();
            const clang::PresumedLoc presumed = sm.getPresumedLoc(
                sm.getExpansionLoc(info.getLocation()), /*UseLineDirectives=*/false);
            if (presumed.isInvalid()
                || !std::string_view(presumed.getFilename()).starts_with("input_line_"))
            {
                allErrorsInInput = false;
                return;
            }
            errorInputLocations.emplace(presumed.getFilename(), presumed.getLine());
        }
    };

    struct DiagnosticScope
    {
        clang::DiagnosticsEngine& diagnostics;
        clang::DiagnosticConsumer* previous;
        // setClient(..., false) deletes an owned client, so hold it for the restore.
        std::unique_ptr<clang::DiagnosticConsumer> ownedPrevious;
        CountingDiagnosticConsumer consumer;

        explicit DiagnosticScope(clang::DiagnosticsEngine& d)
            : diagnostics(d), previous(d.getClient()), ownedPrevious(d.takeClient())
        {
            diagnostics.Reset(/*soft*/ true);
            diagnostics.setSuppressAllDiagnostics(false);
            diagnostics.setClient(&consumer, /*ShouldOwnClient*/ false);
        }

        ~DiagnosticScope()
        {
            consumer.FinalizeKeys();
            if (ownedPrevious != nullptr)
                diagnostics.setClient(ownedPrevious.release(), /*ShouldOwnClient*/ true);
            else
                diagnostics.setClient(previous, /*ShouldOwnClient*/ false);
            diagnostics.setSuppressAllDiagnostics(true);
            diagnostics.Reset(/*soft*/ true);
        }
    };

    struct IncrementalParseStateRestore
    {
        clang::Preprocessor& preprocessor;
        clang::LangOptions& langOptions;
        CountingDiagnosticConsumer& diagnostics;
        bool incrementalExtensions;
        std::function<void()> previousOnParseError;
        bool restored = false;

        IncrementalParseStateRestore(clang::Preprocessor& pp, clang::LangOptions& options,
                                     CountingDiagnosticConsumer& consumer)
            : preprocessor(pp), langOptions(options), diagnostics(consumer),
              incrementalExtensions(options.IncrementalExtensions),
              previousOnParseError(consumer.onParseError)
        {
        }

        void Restore()
        {
            if (restored) return;
            preprocessor.setTokenWatcher(nullptr);
            diagnostics.onParseError = std::move(previousOnParseError);
            langOptions.IncrementalExtensions = incrementalExtensions;
            restored = true;
        }

        ~IncrementalParseStateRestore() { Restore(); }
    };

    // Every header an #include named, and who named it. A header an include guard skips
    // still gets its edge, so a later chunk's includes reach what an earlier chunk parsed.
    struct IncludeGraph
    {
        std::unordered_map<const clang::FileEntry*, std::vector<const clang::FileEntry*>> edges;
        std::unordered_set<const clang::FileEntry*> targets;
        // `<name>` -> the header the first `#include <name>` found; resolves a root such as the
        // request prologue's `<new>`.
        std::unordered_map<std::string, const clang::FileEntry*> angled;
        std::vector<std::pair<std::string, std::string>> scopeEdges;   // ExtractRequest::scopeIncludeEdges
        uint64_t version = 0;   // bumped per recorded #include; keys reachability memos
    };

    // Every file `roots` reach in `graph`; false when a root is not a header of the TU.
    bool ReachFromRoots(const IncludeGraph& graph, clang::FileManager& fm,
                        const std::vector<std::string>& roots,
                        std::unordered_set<const clang::FileEntry*>& reached)
    {
        std::vector<const clang::FileEntry*> work;
        for (const std::string& root : roots)
        {
            const clang::FileEntry* entry = nullptr;
            if (root.starts_with("<"))
            {
                auto found = graph.angled.find(root);
                if (found != graph.angled.end()) entry = found->second;
            }
            else if (auto ref = fm.getOptionalFileRef(root))
                entry = &ref->getFileEntry();
            if (entry == nullptr || graph.targets.count(entry) == 0) return false;
            if (reached.insert(entry).second) work.push_back(entry);
        }
        while (!work.empty())
        {
            const clang::FileEntry* current = work.back();
            work.pop_back();
            auto found = graph.edges.find(current);
            if (found == graph.edges.end()) continue;
            for (const clang::FileEntry* child : found->second)
                if (reached.insert(child).second) work.push_back(child);
        }
        return true;
    }

    /*
     * Macros a dependency include brought into this TU. A request whose types come from another
     * import group includes that group's headers here for good (ParseRequest), but each import
     * keeps its own macros: a dependency's `#define M1 (1-1)` must not rewrite `cppsfx::M1` in
     * the group's own chunks, nor in another dependency's header parsed here later. Each macro
     * a parse touched is set to its newest directive from a VISIBLE file: the group's own headers,
     * chunk text, and the files shown during the current Parse - those it entered, and those an
     * include reaches again (an include guard skip included), so a header lexes with what it
     * includes. Between parses only own files are visible. Header guards are never hidden.
     */
    struct DependencyMacroLayer
    {
        clang::Preprocessor* pp = nullptr;
        const IncludeGraph* graph = nullptr;
        std::vector<std::string> ownRoots;
        bool rootsKnown = false;
        uint64_t reachVersion = 0;
        bool reachOk = false;
        std::unordered_set<const clang::FileEntry*> own;
        llvm::SmallPtrSet<clang::IdentifierInfo*, 32> touchedSet;   // since the last Hide
        std::vector<clang::IdentifierInfo*> touched;
        // Every macro a file has a directive for, and the directives this layer appended.
        std::unordered_map<const clang::FileEntry*, llvm::SmallPtrSet<clang::IdentifierInfo*, 4>>
            macrosByFile;
        llvm::SmallPtrSet<const clang::MacroDirective*, 32> synthetic;
        bool anyHidden = false;   // false: clang's own macro state is already the right one
        std::unordered_set<const clang::FileEntry*> shownThisParse;
        std::unordered_set<const clang::FileEntry*> entered;

        void Touch(clang::IdentifierInfo* name)
        {
            if (name != nullptr && touchedSet.insert(name).second) touched.push_back(name);
        }

        // A #define / #undef clang just ran: index it by its file, recompute it after the Parse.
        void Note(clang::IdentifierInfo* name, clang::SourceLocation loc)
        {
            if (name == nullptr) return;
            Touch(name);
            if (const clang::FileEntry* file = FileOf(loc)) macrosByFile[file].insert(name);
        }

        const clang::FileEntry* FileOf(clang::SourceLocation loc) const
        {
            if (loc.isInvalid()) return nullptr;
            clang::SourceManager& sm = pp->getSourceManager();
            auto file = sm.getFileEntryRefForID(sm.getFileID(sm.getExpansionLoc(loc)));
            return file ? &file->getFileEntry() : nullptr;
        }

        // A header file this group's own headers do not reach; predefines and chunk text are own.
        bool InDependencyFile(clang::SourceLocation loc) const
        {
            const clang::FileEntry* file = FileOf(loc);
            return file != nullptr && !own.contains(file);
        }

        bool Visible(clang::SourceLocation loc) const
        {
            const clang::FileEntry* file = FileOf(loc);
            return file == nullptr || own.contains(file) || shownThisParse.contains(file);
        }

        bool RefreshOwn()
        {
            if (!rootsKnown) return false;
            if (reachVersion != graph->version || reachVersion == 0)
            {
                own.clear();
                reachOk = ReachFromRoots(*graph, pp->getFileManager(), ownRoots, own);
                reachVersion = graph->version;
            }
            return reachOk;
        }

        // True when `decl` is defined in a file only a dependency include brought in.
        bool DependencyDeclaration(const clang::Decl* decl)
        {
            return decl != nullptr && RefreshOwn() && InDependencyFile(decl->getLocation());
        }

        // Set `name` to its newest directive from a visible file (undefined when there is none).
        void Recompute(clang::IdentifierInfo* name)
        {
            clang::MacroDirective* latest = pp->getLocalMacroDirectiveHistory(name);
            clang::MacroDirective* real = latest;
            while (real != nullptr && synthetic.contains(real)) real = real->getPrevious();
            if (real == nullptr) return;
            if (auto* guard = llvm::dyn_cast<clang::DefMacroDirective>(real);
                guard != nullptr && guard->getInfo()->isUsedForHeaderGuard())
                return;
            clang::MacroDirective* want = real;
            while (want != nullptr && (synthetic.contains(want) || !Visible(want->getLocation())))
                want = want->getPrevious();
            auto* wantDefinition = llvm::dyn_cast_or_null<clang::DefMacroDirective>(want);
            clang::MacroInfo* wantInfo = wantDefinition != nullptr ? wantDefinition->getInfo() : nullptr;
            auto* nowDefinition = llvm::dyn_cast<clang::DefMacroDirective>(latest);
            if (wantInfo == (nowDefinition != nullptr ? nowDefinition->getInfo() : nullptr)) return;
            anyHidden = true;
            if (wantInfo != nullptr)
                synthetic.insert(pp->appendDefMacroDirective(name, wantInfo,
                                                             wantInfo->getDefinitionLoc()));
            else
            {
                auto* undef = new (pp->getPreprocessorAllocator())
                    clang::UndefMacroDirective(real->getLocation());
                pp->appendMacroDirective(name, undef);
                synthetic.insert(undef);
            }
        }

        // A header entered for the first time this Parse: its own directives are visible.
        void Entered(const clang::FileEntry* file)
        {
            if (file != nullptr) shownThisParse.insert(file);
        }

        // Show the macros of `file` and of every file it includes.
        void ShowReached(const clang::FileEntry* file)
        {
            // `own` is refreshed by Hide: a file this Parse newly reached is entered, so visible.
            if (file == nullptr || !anyHidden || !reachOk) return;
            std::vector<const clang::FileEntry*> work{ file };
            std::vector<clang::IdentifierInfo*> names;
            while (!work.empty())
            {
                const clang::FileEntry* current = work.back();
                work.pop_back();
                if (!shownThisParse.insert(current).second) continue;
                if (auto found = macrosByFile.find(current); found != macrosByFile.end())
                    names.insert(names.end(), found->second.begin(), found->second.end());
                if (auto edges = graph->edges.find(current); edges != graph->edges.end())
                    for (const clang::FileEntry* child : edges->second) work.push_back(child);
            }
            for (clang::IdentifierInfo* name : names)
            {
                Recompute(name);
                Touch(name);
            }
        }

        void Hide()
        {
            shownThisParse.clear();
            if (touched.empty()) return;
            if (!RefreshOwn())
            {
                // Own headers unknown or not in this TU: leave every macro as clang left it.
                if (rootsKnown) { touched.clear(); touchedSet.clear(); }
                return;
            }
            for (clang::IdentifierInfo* name : touched) Recompute(name);
            touched.clear();
            touchedSet.clear();
        }
    };

    // True when loc lies in a file entered through #include (a header). The Interpreter's own
    // input buffers (input_line_N, CFlat's chunk text) also carry an include location, but it
    // is the start of the empty main file; a real header's is an #include in another buffer.
    bool LocInHeaderFile(clang::SourceManager& sm, clang::SourceLocation loc)
    {
        if (loc.isInvalid()) return false;
        const clang::SourceLocation includeLoc
            = sm.getIncludeLoc(sm.getFileID(sm.getExpansionLoc(loc)));
        return includeLoc.isValid() && sm.getFileID(includeLoc) != sm.getMainFileID();
    }

    class IncludeCollector : public clang::PPCallbacks
    {
    public:
        clang::Preprocessor& pp;
        std::vector<std::string>& files;
        std::vector<clang::FileID>& fileIds;
        IncludeGraph& graph;
        // Header text never gets the incremental top-level-statement extension; leaving a
        // header back into chunk text restores it so the input end token still forms.
        clang::LangOptions& langOptions;
        const bool incrementalExtensions;

        DependencyMacroLayer& macroLayer;

        IncludeCollector(clang::Preprocessor& p, std::vector<std::string>& f,
                         std::vector<clang::FileID>& ids, IncludeGraph& g,
                         clang::LangOptions& opts, DependencyMacroLayer& layer)
            : pp(p), files(f), fileIds(ids), graph(g), langOptions(opts),
              incrementalExtensions(opts.IncrementalExtensions), macroLayer(layer) {}

        // An include guard skip still makes the header's macros visible, as a parse would.
        void FileSkipped(const clang::FileEntryRef& file, const clang::Token&,
                         clang::SrcMgr::CharacteristicKind) override
        {
            macroLayer.ShowReached(&file.getFileEntry());
        }

        void MacroDefined(const clang::Token& name, const clang::MacroDirective*) override
        {
            macroLayer.Note(name.getIdentifierInfo(), name.getLocation());
        }

        void MacroUndefined(const clang::Token& name, const clang::MacroDefinition&,
                            const clang::MacroDirective*) override
        {
            macroLayer.Note(name.getIdentifierInfo(), name.getLocation());
        }

        void FileChanged(clang::SourceLocation loc, FileChangeReason reason,
                         clang::SrcMgr::CharacteristicKind, clang::FileID) override
        {
            // Every Parse call (preludes, bodies, later chunks) sees headers as clang++ does;
            // entering or returning to an input buffer restores the chunk's extension.
            clang::SourceManager& sources = pp.getSourceManager();
            const bool intoMainFile = loc.isValid()
                && sources.getFileID(sources.getExpansionLoc(loc)) == sources.getMainFileID();
            // Leaving an input buffer for the empty main file only forms the input-end token;
            // whatever the buffer decided (eof after a parse error) stands.
            if ((reason == EnterFile || reason == ExitFile) && !intoMainFile)
                langOptions.IncrementalExtensions
                    = LocInHeaderFile(sources, loc) ? false : incrementalExtensions;
            if (reason != EnterFile) return;
            // A header entered again lexes with the macros it defined (DependencyMacroLayer).
            if (LocInHeaderFile(sources, loc))
                if (auto entry = sources.getFileEntryRefForID(sources.getFileID(loc)))
                {
                    if (!macroLayer.entered.insert(&entry->getFileEntry()).second)
                        macroLayer.ShowReached(&entry->getFileEntry());
                    else
                        macroLayer.Entered(&entry->getFileEntry());
                }
            clang::SourceManager& sm = sources;
            llvm::StringRef file = sm.getFilename(loc);
            if (file.empty()) return;
            files.push_back(file.str());
            fileIds.push_back(sm.getFileID(loc));
        }

        void InclusionDirective(clang::SourceLocation hashLoc, const clang::Token&,
                                llvm::StringRef spelled, bool angled, clang::CharSourceRange,
                                clang::OptionalFileEntryRef file, llvm::StringRef,
                                llvm::StringRef, const clang::Module*, bool,
                                clang::SrcMgr::CharacteristicKind) override
        {
            if (!file) return;
            const clang::FileEntry* target = &file->getFileEntry();
            ++graph.version;
            graph.targets.insert(target);
            clang::SourceManager& sm = pp.getSourceManager();
            if (auto includer = sm.getFileEntryRefForID(sm.getFileID(sm.getExpansionLoc(hashLoc))))
                graph.edges[&includer->getFileEntry()].push_back(target);
            if (angled) graph.angled.emplace("<" + spelled.str() + ">", target);
            std::pair<std::string, std::string> edge;
            if (cflat_cinterop::ScopeIncludeEdge(pp, hashLoc, spelled.str(), angled,
                                                 file->getName().str(), edge))
                graph.scopeEdges.push_back(std::move(edge));
        }
    };

    /*
     * A request chunk is one Interpreter::Parse, and a PTU with any error is rolled back whole.
     * A request TU instead error-recovers each top-level ODR-use on its own. Emulate that: split
     * the chunk into top-level declarations by brace depth, drop the ones an error blamed, and
     * let the caller re-parse. Marker typedefs and preprocessor lines are never dropped - an
     * error there is a real request failure. False when nothing droppable was blamed.
     */
    bool DropBlamedDeclarations(const std::string& source, const std::set<unsigned>& blamed,
                                const std::set<std::string>& failedMembers,
                                std::string& kept, std::string& dropped)
    {
        kept.clear();
        dropped.clear();
        bool droppedAny = false;
        std::string segment;
        bool segmentBlamed = false;
        int depth = 0;
        unsigned line = 0;
        size_t pos = 0;
        while (pos < source.size())
        {
            size_t end = source.find('\n', pos);
            if (end == std::string::npos) end = source.size(); else ++end;
            const std::string text = source.substr(pos, end - pos);
            pos = end;
            ++line;
            for (char c : text)
            {
                if (c == '{') ++depth;
                else if (c == '}') --depth;
            }
            segment += text;
            if (blamed.count(line) != 0) segmentBlamed = true;
            if (depth > 0) continue;
            depth = 0;
            const size_t first = segment.find_first_not_of(" \t\r\n");
            const bool protectedSegment = first == std::string::npos || segment[first] == '#'
                || segment.find("typedef ") != std::string::npos;
            if (!protectedSegment && !segmentBlamed)
                for (const std::string& member : failedMembers)
                    if (segment.find("::" + member + ")") != std::string::npos
                        || segment.find("->" + member + "(") != std::string::npos
                        || segment.find("." + member + "(") != std::string::npos)
                    {
                        segmentBlamed = true;
                        break;
                    }
            if (segmentBlamed && !protectedSegment)
            {
                dropped += segment;
                droppedAny = true;
            }
            else
            {
                if (segmentBlamed) return false;
                kept += segment;
            }
            segment.clear();
            segmentBlamed = false;
        }
        kept += segment;
        return droppedAny;
    }

    /*
     * A failed Parse does not roll back everything: an explicit instantiation stays done, and
     * CodeGen keeps the definitions it already emitted. So a retry drops every explicit
     * instantiation (it ran already) and renames the ODR-use helpers, which exist only to force
     * instantiation, so they cannot collide with their emitted first copies.
     */
    std::string PrepareRetryChunk(const std::string& source, unsigned attempt)
    {
        std::string result;
        size_t pos = 0;
        while (pos < source.size())
        {
            size_t end = source.find('\n', pos);
            end = end == std::string::npos ? source.size() : end + 1;
            if (source.compare(pos, 15, "template class ") != 0)
                result.append(source, pos, end - pos);
            pos = end;
        }
        const std::string prefix = "__cflat_inc_";
        const std::string retryTag = "r" + std::to_string(attempt) + "_";
        pos = 0;
        while ((pos = result.find(prefix, pos)) != std::string::npos)
        {
            size_t cursor = pos + prefix.size();
            while (cursor < result.size() && std::isdigit((unsigned char)result[cursor])) ++cursor;
            if (cursor > pos + prefix.size() && cursor < result.size() && result[cursor] == '_')
            {
                // Replace an earlier retry's tag ("r1_") so a second retry gets fresh names too.
                size_t tagEnd = cursor + 1;
                if (tagEnd < result.size() && result[tagEnd] == 'r')
                {
                    size_t digits = tagEnd + 1;
                    while (digits < result.size() && std::isdigit((unsigned char)result[digits]))
                        ++digits;
                    if (digits > tagEnd + 1 && digits < result.size() && result[digits] == '_')
                        tagEnd = digits + 1;
                }
                // "use" helpers and "thk" thunk-name suffixes (ExtractRequest::cxxThunkSuffix).
                if (result.compare(tagEnd, 3, "use") == 0 || result.compare(tagEnd, 3, "thk") == 0)
                    result.replace(cursor + 1, tagEnd - (cursor + 1), retryTag);
            }
            pos = cursor;
        }
        return result;
    }

    /*
     * Private Parser members the lazy-body scheme needs. An explicit instantiation may name a
     * private member (access is not checked there); the friend hands the pointer out.
     */
    struct ParserSkipBodiesTag { using type = bool clang::Parser::*; };
    struct ParserLateParseTag { using type = void (*)(void*, clang::LateParsedTemplate&); };
    template <typename Tag, typename Tag::type Member>
    struct PrivateMember
    {
        friend typename Tag::type AccessPrivate(Tag) { return Member; }
    };
    ParserSkipBodiesTag::type AccessPrivate(ParserSkipBodiesTag);
    ParserLateParseTag::type AccessPrivate(ParserLateParseTag);
    template struct PrivateMember<ParserSkipBodiesTag, &clang::Parser::SkipFunctionBodies>;
    template struct PrivateMember<ParserLateParseTag, &clang::Parser::LateTemplateParserCallback>;

    /*
     * Bodies of inline non-template functions skipped by the group's header parse, kept as the
     * preprocessed tokens the parser saw so the demand pass can parse only the bodies it emits.
     * The parser skips a body by lexing it fresh, and the token watcher reports each fresh token
     * once in stream order, so a skipped body is the balanced '{' ... '}' run after its '{'.
     */
    struct LazyBodies
    {
        struct Body
        {
            std::vector<clang::Token> tokens;
            clang::FPOptions fpo;
        };
        std::unordered_map<std::string, std::string> replayedPoison;
        // FailureKeys of each restored or late-parsed poison verdict (by body key), and per
        // failed instantiation the keys of the error groups whose backtrace named it.
        std::unordered_map<std::string, std::vector<std::string>> replayedPoisonKeys;
        std::unordered_map<const clang::FunctionDecl*, std::vector<std::string>> declKeys;
        const clang::FunctionDecl* poisonSource = nullptr;  // whose verdict poisonDiagnostic is
        std::vector<std::string> KeysOf(const clang::FunctionDecl* function) const
        {
            std::vector<std::string> keys;
            if (function == nullptr) return keys;
            auto add = [&](const std::vector<std::string>& more) {
                for (const auto& key : more)
                    if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
            };
            if (auto found = declKeys.find(function); found != declKeys.end()) add(found->second);
            if (auto found = replayedPoisonKeys.find(BodyVerdictKey(function));
                found != replayedPoisonKeys.end())
                add(found->second);
            return keys;
        }
        bool active = false;                 // only during the group's header Parse
        clang::Parser* parser = nullptr;
        clang::Sema* sema = nullptr;
        std::deque<clang::Token> recent;     // locates the '{' the parser already consumed
        Body* capturing = nullptr;
        unsigned depth = 0;
        std::unordered_map<clang::FunctionDecl*, Body> bodies;
        std::unordered_set<std::string> noDeferBodyKeys;
        std::vector<std::string> lookupTaintedBodyKeys;
        std::vector<clang::CXXDestructorDecl*> skippedVirtualDtors;
        std::unordered_map<const clang::CXXRecordDecl*, bool> classDeleteCache;
        std::unordered_map<const clang::CXXRecordDecl*, std::string> vtableDeleteResults;
        cflat_cinterop::CxxDemandPlan* plan = nullptr;   // the group's, for the demand pass
        std::unordered_map<const clang::FunctionDecl*, std::string>* poisoned = nullptr;
        const std::unordered_map<const clang::FunctionDecl*, std::string>* causes = nullptr;
        std::string poisonDiagnostic;
        // Clang's error for a virtual destructor whose operator delete is unusable.
        std::string vtableDeleteDiagnostic;
        // Impl::causes: a use that walks into the destructor is refused with its clang text.
        std::unordered_map<const clang::FunctionDecl*, std::string>* vtableCauses = nullptr;
        const clang::FunctionDecl* poisonedDecl = nullptr;   // the poisoned body the walk reached
        std::unordered_set<const clang::FunctionDecl*> walked;
        std::unordered_set<const clang::CXXRecordDecl*> vtableRecords;

        void Observe(const clang::Token& token)
        {
            if (capturing != nullptr)
            {
                capturing->tokens.push_back(token);
                if (token.is(clang::tok::l_brace)) ++depth;
                else if (token.is(clang::tok::r_brace) && --depth == 0) capturing = nullptr;
                return;
            }
            recent.push_back(token);
            if (recent.size() > 64) recent.pop_front();
        }

        bool HasClassSpecificDelete(const clang::CXXRecordDecl* record)
        {
            if (record == nullptr || sema == nullptr) return false;
            const clang::CXXRecordDecl* definition = record->getDefinition();
            if (definition == nullptr) return false;
            const clang::CXXRecordDecl* canonical = definition->getCanonicalDecl();
            if (auto cached = classDeleteCache.find(canonical); cached != classDeleteCache.end())
                return cached->second;

            const clang::DeclarationName deleteName =
                sema->getASTContext().DeclarationNames.getCXXOperatorName(clang::OO_Delete);
            bool found = !definition->lookup(deleteName).empty();
            if (!found)
                for (const clang::CXXBaseSpecifier& base : definition->bases())
                    if (HasClassSpecificDelete(base.getType()->getAsCXXRecordDecl()))
                    {
                        found = true;
                        break;
                    }
            classDeleteCache.emplace(canonical, found);
            return found;
        }

        // poison: mark the destructor invalid on failure so CodeGen never reaches it. Extraction
        // passes false: it only records the verdict, and a poisoned destructor is then unfindable.
        std::string ResolveVTableDelete(const clang::CXXRecordDecl* record,
                                        bool classSpecificOnly = false, bool poison = true)
        {
            if (record == nullptr || sema == nullptr) return {};
            const clang::CXXRecordDecl* definition = record->getDefinition();
            if (definition == nullptr || definition->isDependentContext()
                || definition->isInvalidDecl()) return {};
            if (classSpecificOnly && !HasClassSpecificDelete(definition)) return {};
            const clang::CXXRecordDecl* canonical = definition->getCanonicalDecl();
            auto* dtor = definition->getDestructor();
            if (auto cached = vtableDeleteResults.find(canonical);
                cached != vtableDeleteResults.end())
            {
                // Extraction cached the verdict unpoisoned; a later demand must still poison the
                // destructor, or CodeGen's deferred emission reaches it with no operator delete.
                if (poison && !cached->second.empty() && dtor != nullptr
                    && !dtor->isInvalidDecl())
                {
                    dtor->setInvalidDecl();
                    if (vtableCauses != nullptr) vtableCauses->emplace(dtor, cached->second);
                }
                return cached->second;
            }

            const clang::FunctionDecl* body = nullptr;
            if (dtor == nullptr || !dtor->isVirtual() || dtor->isDeleted()
                || dtor->isInvalidDecl() || !dtor->isDefined(body)
                || body == nullptr || body->isInvalidDecl()
                || (dtor->getOperatorDelete() != nullptr
                    && !HasClassSpecificDelete(definition)))
            {
                vtableDeleteResults.emplace(canonical, std::string());
                return {};
            }

            clang::Sema::ContextRAII inDtor(*sema, dtor);
            std::optional<DiagnosticScope> isolatedDiagnostics;
            if (classSpecificOnly)
                isolatedDiagnostics.emplace(sema->getDiagnostics());
            auto* counting = dynamic_cast<CountingDiagnosticConsumer*>(
                sema->getDiagnostics().getClient());
            const unsigned before = counting != nullptr ? counting->errors : 0;
            const bool failed = sema->CheckDestructor(dtor)
                || dtor->getOperatorDelete() == nullptr;
            if (!failed)
            {
                vtableDeleteResults.emplace(canonical, std::string());
                return {};
            }

            if (poison) dtor->setInvalidDecl();
            std::string text = counting != nullptr && counting->errors > before
                ? counting->lastError
                : "'operator delete' of a virtual destructor is unusable";
            vtableDeleteResults.emplace(canonical, text);
            if (poison && vtableCauses != nullptr) vtableCauses->emplace(dtor, text);
            return text;
        }

        bool Skip(clang::Decl* decl)
        {
            if (!active || capturing != nullptr || parser == nullptr) return false;
            auto* fd = llvm::dyn_cast<clang::FunctionDecl>(decl);
            if (fd == nullptr) return false;
            if (fd->isTemplated() || !fd->isInlined() || fd->getReturnType()->isUndeducedType()
                || fd->getTemplateSpecializationKind() != clang::TSK_Undeclared
                || fd->getParentFunctionOrMethod() != nullptr || fd->hasAttr<clang::UsedAttr>()
                || fd->isMultiVersion())
                return false;
            if (!noDeferBodyKeys.empty() && noDeferBodyKeys.count(StableFunctionKey(fd)) != 0)
                return false;
            // An internal free function's body is its cross-group identity (StaticInlineBodyKey).
            if (!llvm::isa<clang::CXXMethodDecl>(fd)
                && (fd->isInAnonymousNamespace() || fd->getStorageClass() == clang::SC_Static))
                return false;
            // A ctor-initializer or function-try-block is not a plain brace run; parse those.
            const clang::Token& open = parser->getCurToken();
            if (!open.is(clang::tok::l_brace)) return false;
            size_t at = recent.size();
            while (at > 0 && !(recent[at - 1].is(clang::tok::l_brace)
                               && recent[at - 1].getLocation() == open.getLocation()))
                --at;
            if (at == 0) return false;
            // hasInlineBody() (the key-function choice, so vtable linkage) must not change.
            fd->setWillHaveBody(true);
            Body& body = bodies[fd];
            body.tokens.assign(recent.begin() + (at - 1), recent.end());
            body.fpo = sema->getCurFPFeatures();
            recent.clear();
            depth = 0;
            for (const clang::Token& token : body.tokens)
            {
                if (token.is(clang::tok::l_brace)) ++depth;
                else if (token.is(clang::tok::r_brace)) --depth;
            }
            if (depth != 0) capturing = &body;
            // Recorded now, filtered later: the body is parsed mid-class, so a delete declared
            // after the destructor is not in the class's lookup yet.
            if (auto* dtor = llvm::dyn_cast<clang::CXXDestructorDecl>(fd);
                dtor != nullptr && dtor->isVirtual() && !dtor->isDeleted()
                && !dtor->isInvalidDecl() && !dtor->getParent()->isDependentContext())
                skippedVirtualDtors.push_back(dtor);
            return true;
        }

        /*
         * Stable across parses and across Skip() vs replay: qualified name, parameter types and
         * method qualifiers. Not the function type - an implicit destructor's noexcept is
         * computed after Skip() sees it, so the type spelling differs between the two.
         */
        std::string StableFunctionKey(const clang::FunctionDecl* fd) const
        {
            const clang::FunctionDecl* first = fd->getFirstDecl();
            const clang::PrintingPolicy& policy = sema->getASTContext().getPrintingPolicy();
            std::string key = first->getQualifiedNameAsString() + "|(";
            for (unsigned i = 0; i < first->getNumParams(); ++i)
            {
                if (i != 0) key += ", ";
                key += first->getParamDecl(i)->getType().getCanonicalType().getAsString(policy);
            }
            key += ")";
            if (first->isVariadic()) key += "...";
            if (const auto* method = llvm::dyn_cast<clang::CXXMethodDecl>(first))
            {
                if (method->isConst()) key += " const";
                if (method->isVolatile()) key += " volatile";
                if (method->getRefQualifier() == clang::RQ_LValue) key += " &";
                if (method->getRefQualifier() == clang::RQ_RValue) key += " &&";
            }
            return key;
        }

        /*
         * A replayed body is lookup-tainted when a non-dependent call or function reference in it
         * resolved to a declaration clang could not have seen at the body's point of definition.
         * That point is the body's `{`, except inside a class: member and friend bodies are
         * complete-class contexts, parsed at the outermost enclosing class's closing `}`.
         * The callee position is its earliest explicit redeclaration (forward and friend
         * declarations count); builtins and implicit declarations are never tainted.
         */
        bool FindLookupTaint(clang::FunctionDecl* fd, const Body& body)
        {
            if (body.tokens.empty() || fd->isTemplated()
                || fd->getTemplateSpecializationKind() != clang::TSK_Undeclared)
                return false;
            clang::SourceManager& sources = sema->getSourceManager();
            clang::SourceLocation reference = body.tokens.front().getLocation();
            const clang::CXXRecordDecl* outermost = nullptr;
            for (const clang::DeclContext* dc = fd->getLexicalDeclContext();
                 dc != nullptr && dc->isRecord(); dc = dc->getLexicalParent())
                outermost = llvm::dyn_cast<clang::CXXRecordDecl>(dc);
            if (outermost != nullptr) reference = outermost->getBraceRange().getEnd();
            if (reference.isInvalid()) return false;
            reference = sources.getExpansionLoc(reference);
            const clang::SourceLocation bodyEnd = sources.getExpansionLoc(body.tokens.back().getLocation());
            // Declared inside this body (a lambda, local class, block-scope using) precedes its use.
            auto later = [&](clang::SourceLocation loc) {
                if (loc.isInvalid()) return false;
                loc = sources.getExpansionLoc(loc);
                return loc != reference && sources.isBeforeInTranslationUnit(reference, loc)
                    && !sources.isBeforeInTranslationUnit(loc, bodyEnd);
            };
            std::vector<clang::Stmt*> work;
            if (fd->getBody() != nullptr) work.push_back(fd->getBody());
            bool found = false;
            auto inspect = [&](const clang::FunctionDecl* target) {
                if (target == nullptr || found || target->getBuiltinID() != 0) return;
                clang::SourceLocation earliest;
                auto note = [&](const clang::Decl* redecl) {
                    if (redecl->isImplicit() || redecl->getLocation().isInvalid()) return;
                    const clang::SourceLocation loc = sources.getExpansionLoc(redecl->getLocation());
                    if (earliest.isInvalid() || sources.isBeforeInTranslationUnit(loc, earliest))
                        earliest = loc;
                };
                for (const clang::FunctionDecl* redecl : target->redecls()) note(redecl);
                // A specialization sits where its pattern was defined; the template or member
                // it came from was declared (and visible) at its earliest declaration.
                for (const clang::FunctionTemplateDecl* primary = target->getPrimaryTemplate();
                     primary != nullptr; primary = primary->getInstantiatedFromMemberTemplate())
                    for (const clang::RedeclarableTemplateDecl* redecl : primary->redecls())
                        note(redecl);
                for (const clang::FunctionDecl* pattern = target->getInstantiatedFromMemberFunction();
                     pattern != nullptr; pattern = pattern->getInstantiatedFromMemberFunction())
                    for (const clang::FunctionDecl* redecl : pattern->redecls()) note(redecl);
                if (later(earliest)) found = true;
            };
            while (!work.empty() && !found)
            {
                clang::Stmt* stmt = work.back();
                work.pop_back();
                if (auto* call = llvm::dyn_cast<clang::CallExpr>(stmt))
                {
                    if (!call->isTypeDependent() && !call->isValueDependent())
                        inspect(call->getDirectCallee());
                }
                else if (auto* ref = llvm::dyn_cast<clang::DeclRefExpr>(stmt))
                {
                    if (!ref->isTypeDependent() && !ref->isValueDependent())
                    {
                        inspect(llvm::dyn_cast<clang::FunctionDecl>(ref->getDecl()));
                        // A later using-declaration brings in an earlier function (f3 shape).
                        if (auto* shadow = llvm::dyn_cast<clang::UsingShadowDecl>(ref->getFoundDecl()))
                            if (llvm::isa<clang::FunctionDecl>(ref->getDecl())
                                && later(shadow->getIntroducer()->getLocation()))
                                found = true;
                    }
                }
                else if (auto* local = llvm::dyn_cast<clang::DeclStmt>(stmt))
                {
                    // Member bodies of a local class are not statement children of this body.
                    std::vector<const clang::DeclContext*> records;
                    for (clang::Decl* decl : local->decls())
                        if (auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(decl))
                            records.push_back(record);
                    while (!records.empty())
                    {
                        const clang::DeclContext* record = records.back();
                        records.pop_back();
                        for (clang::Decl* member : record->decls())
                        {
                            if (auto* nested = llvm::dyn_cast<clang::CXXRecordDecl>(member))
                                records.push_back(nested);
                            else if (auto* method = llvm::dyn_cast<clang::FunctionDecl>(member))
                                if (method->getBody() != nullptr) work.push_back(method->getBody());
                        }
                    }
                }
                for (clang::Stmt* child : stmt->children())
                    if (child != nullptr) work.push_back(child);
            }
            if (found)
            {
                // Always reported, even when Skip() was told not to defer it: the caller must
                // see every tainted replay, never a silent one.
                const std::string key = StableFunctionKey(fd);
                noDeferBodyKeys.insert(key);
                if (std::find(lookupTaintedBodyKeys.begin(), lookupTaintedBodyKeys.end(), key)
                    == lookupTaintedBodyKeys.end())
                    lookupTaintedBodyKeys.push_back(key);
            }
            return found;
        }

        // A still-skipped function's lazy body, or null.
        Body* Find(const clang::FunctionDecl* fd)
        {
            const clang::FunctionDecl* definition = nullptr;
            if (fd == nullptr || !fd->isDefined(definition)) return nullptr;
            auto it = bodies.find(const_cast<clang::FunctionDecl*>(definition));
            return it == bodies.end() ? nullptr : &it->second;
        }

        /*
         * For the demand pass: CodeGen treats a skipped body as a declaration, but would emit a
         * late-parsed one with no body. Outside it every predicate must see "defined", as it did.
         */
        void MarkPending(bool forCodeGen)
        {
            for (auto& [fd, body] : bodies)
            {
                fd->setLateTemplateParsed(!forCodeGen);
                fd->setHasSkippedBody(forCodeGen);
                fd->setWillHaveBody(true);
            }
        }

        // Callees a parsed body names directly; their skipped bodies are parsed with it.
        struct CalleeWalk : clang::RecursiveASTVisitor<CalleeWalk>
        {
            std::vector<const clang::FunctionDecl*> found;
            bool shouldVisitImplicitCode() const { return true; }
            // Unevaluated operands (decltype in a local typedef - MSVC ppltasks - sizeof, noexcept)
            // call nothing; instantiating their callee can fire std::declval's static_assert.
            bool TraverseTypeLoc(clang::TypeLoc, bool = true) { return true; }
            bool TraverseUnaryExprOrTypeTraitExpr(clang::UnaryExprOrTypeTraitExpr*,
                                                  DataRecursionQueue* = nullptr) { return true; }
            bool TraverseCXXNoexceptExpr(clang::CXXNoexceptExpr*,
                                         DataRecursionQueue* = nullptr) { return true; }
            bool TraverseRequiresExpr(clang::RequiresExpr*,
                                      DataRecursionQueue* = nullptr) { return true; }
            bool TraverseConceptSpecializationExpr(clang::ConceptSpecializationExpr*,
                                                   DataRecursionQueue* = nullptr) { return true; }
            void Note(const clang::FunctionDecl* fd) { if (fd != nullptr) found.push_back(fd); }
            std::vector<clang::VarDecl*> storage;
            bool VisitDeclRefExpr(clang::DeclRefExpr* e)
            {
                Note(llvm::dyn_cast<clang::FunctionDecl>(e->getDecl()));
                if (auto* var = llvm::dyn_cast<clang::VarDecl>(e->getDecl());
                    var != nullptr && var->hasGlobalStorage() && !var->isStaticLocal())
                    storage.push_back(var);
                return true;
            }
            bool VisitMemberExpr(clang::MemberExpr* e)
            {
                Note(llvm::dyn_cast<clang::FunctionDecl>(e->getMemberDecl()));
                return true;
            }
            std::vector<const clang::CXXRecordDecl*> constructed;
            bool VisitCXXConstructExpr(clang::CXXConstructExpr* e)
            {
                Note(e->getConstructor());
                if (e->getConstructor() != nullptr)
                    constructed.push_back(e->getConstructor()->getParent());
                return true;
            }
            // An inheriting constructor calls its base through this node, not a CXXConstructExpr.
            bool VisitCXXInheritedCtorInitExpr(clang::CXXInheritedCtorInitExpr* e)
            {
                Note(e->getConstructor());
                return true;
            }
            // A delete CodeGen devirtualizes (non-virtual or final destructor) calls it directly.
            bool VisitCXXDeleteExpr(clang::CXXDeleteExpr* e)
            {
                Note(e->getOperatorDelete());
                const clang::QualType destroyed = e->getDestroyedType();
                const auto* record = destroyed.isNull() ? nullptr
                    : destroyed->getBaseElementTypeUnsafe()->getAsCXXRecordDecl();
                if (record == nullptr || !record->hasDefinition()) return true;
                const clang::CXXDestructorDecl* dtor = record->getDefinition()->getDestructor();
                if (dtor != nullptr && (!dtor->isVirtual() || dtor->hasAttr<clang::FinalAttr>()
                                        || record->getDefinition()->isEffectivelyFinal()))
                    Note(dtor);
                return true;
            }
            bool VisitCXXBindTemporaryExpr(clang::CXXBindTemporaryExpr* e)
            {
                Note(e->getTemporary()->getDestructor());
                return true;
            }
            bool recovery = false;
            bool VisitRecoveryExpr(clang::RecoveryExpr*) { recovery = true; return true; }
            bool VisitVarDecl(clang::VarDecl* var)
            {
                if (const auto* record = var->getType()->getAsCXXRecordDecl())
                    if (record->hasDefinition()) Note(record->getDestructor());
                return true;
            }
        };

        /*
         * clang's late-parse entry resets CurContext to ASTContext's TU, which in the Interpreter
         * is the NEWEST partial TU, then re-pushes the body's lexical scopes outermost first. A
         * scope opened in an older chunk hangs off that chunk's TU, so the first push is out of
         * order. For the parse, the outermost scope is re-homed to the current TU; both TUs share
         * one primary context, and lookup walks semantic parents, so only the push check sees it.
         */
        struct LexicalTuRehome
        {
            clang::Decl* outer = nullptr;
            clang::DeclContext* writtenTU = nullptr;
            bool wasSemantic = false;
            clang::Decl::ModuleOwnershipKind ownership{};

            LexicalTuRehome(clang::FunctionDecl* fd, clang::DeclContext* currentTU)
            {
                clang::Decl* top = nullptr;
                for (clang::DeclContext* dc = fd->getLexicalDeclContext();
                     dc != nullptr && !dc->isTranslationUnit(); dc = dc->getLexicalParent())
                    top = clang::Decl::castFromDeclContext(dc);
                if (top == nullptr || top->getLexicalDeclContext() == currentTU) return;
                outer = top;
                writtenTU = top->getLexicalDeclContext();
                wasSemantic = top->getDeclContext() == writtenTU;
                ownership = top->getModuleOwnershipKind();
                outer->setLexicalDeclContext(currentTU);
            }
            ~LexicalTuRehome()
            {
                if (outer == nullptr) return;
                // setDeclContext drops the lexical/semantic split the re-home allocated.
                if (wasSemantic) outer->setDeclContext(writtenTU);
                else outer->setLexicalDeclContext(writtenTU);
                if (outer->getModuleOwnershipKind() != ownership)
                    outer->setModuleOwnershipKind(ownership);
            }
        };

        // Parse one skipped body where it was written (clang's MS late-parse entry re-enters
        // its lexical scopes). A body that does not compile leaves `fd` declared only.
        bool ParseOne(clang::FunctionDecl* fd, std::string& failure)
        {
            auto it = bodies.find(fd);
            if (it == bodies.end()) return false;
            Body body = std::move(it->second);
            bodies.erase(it);
            clang::LateParsedTemplate late;
            late.D = fd;
            late.FPO = body.fpo;
            late.Toks.append(body.tokens.begin(), body.tokens.end());
            /*
             * A namespace-scope definition is skipped only after ActOnStartOfFunctionDef added its
             * named parameters to fd's decls; the late parse adds them again. Re-adding a listed
             * decl links the chain into a cycle (Release has no assert), and any decls() walk of
             * fd - MS ABI CodeGen's dllimport inlining check - then never ends.
             */
            for (clang::ParmVarDecl* param : fd->parameters())
                if (param->getIdentifier() != nullptr && fd->containsDecl(param))
                    fd->removeDecl(param);
            clang::DiagnosticErrorTrap trap(sema->getDiagnostics());
            auto* counting = dynamic_cast<CountingDiagnosticConsumer*>(
                sema->getDiagnostics().getClient());
            const size_t textBefore = counting != nullptr ? counting->allText.size() : 0;
            const size_t groupsBefore = counting != nullptr ? counting->errorGroups.size() : 0;
            fd->setHasSkippedBody(false);
            fd->setLateTemplateParsed(true);
            // A namespace-scope body was skipped after ActOnStartOfFunctionDef added the params to
            // fd; the late parse re-adds them, so take them out first (else the decl list cycles).
            for (clang::ParmVarDecl* param : fd->parameters())
                if (fd->containsDecl(param)) fd->removeDecl(param);
            {
                LexicalTuRehome rehome(fd, sema->getASTContext().getTranslationUnitDecl());
                AccessPrivate(ParserLateParseTag{})(parser, late);
            }
            /*
             * The late parse leaves its token stream (pointing into `late`) as the current token
             * lexer; the next Interpreter::Parse would enter its file inside it. Drain to the
             * input end the way IncrementalParser does after a DelayedTemplateParsing parse.
             */
            if (!active)
            {
                clang::Token drained;
                do parser->getPreprocessor().Lex(drained);
                while (drained.isNot(clang::tok::annot_repl_input_end)
                       && drained.isNot(clang::tok::eof));
            }
            sema->PerformPendingInstantiations();
            fd->setLateTemplateParsed(false);
            if (!trap.hasErrorOccurred() && fd->getBody() != nullptr)
            {
                // A tainted body compiled; it is recorded for the caller's recovery parse, which
                // discards this group, so it is not a body failure here.
                FindLookupTaint(fd, body);
                return true;
            }
            fd->setBody(nullptr);
            fd->setHasSkippedBody(true);
            // Keep the declaration valid so clang can still parse later callers of this member.
            // The poison maps retain the refusal and block calls to this bodyless declaration.
            // Only this late parse's errors: allText spans the whole request.
            std::string own = counting != nullptr && counting->allText.size() > textBefore
                ? counting->allText.substr(textBefore) : std::string();
            if (!own.empty() && own.front() == '\n') own.erase(0, 1);
            const std::string verdict = !own.empty() ? own
                : "failed to instantiate '" + fd->getQualifiedNameAsString() + "'";
            replayedPoison.try_emplace(BodyVerdictKey(fd), verdict);
            if (poisoned != nullptr) poisoned->try_emplace(fd, verdict);
            if (counting != nullptr)
                for (const auto& key : counting->KeysSince(groupsBefore))
                    if (auto& keys = declKeys[fd];
                        std::find(keys.begin(), keys.end(), key) == keys.end())
                        keys.push_back(key);
            if (failure.empty()) failure = fd->getQualifiedNameAsString();
            return false;
        }

        /*
         * Parse every skipped body CodeGen can reach from `work`: walk each reached body (skipped
         * or not) for callees, destructors a destructor runs implicitly, and the virtual members
         * of a record whose vtable this module defines. The demand pass's ODR-use closure
         * still catches anything this misses, one round later. Returns bodies parsed.
         */
        unsigned MaterializeReachable(std::vector<const clang::FunctionDecl*> work,
                                      std::string& failure)
        {
            unsigned parsed = 0;
            poisonDiagnostic.clear();
            poisonSource = nullptr;
            vtableDeleteDiagnostic.clear();
            poisonedDecl = nullptr;
            // Bodies this walk reaches before failing: forgotten, so a later walk through
            // them (another wrapper into the same inheriting constructor) fails again.
            std::vector<const clang::FunctionDecl*> walkedNow;
            std::vector<clang::FunctionDecl*> addNow;
            clang::Scope tuScope(nullptr, clang::Scope::DeclScope, sema->getDiagnostics());
            const bool lendScope = sema->TUScope == nullptr;
            if (lendScope) sema->TUScope = &tuScope;
            clang::ASTContext& ctx = sema->getASTContext();
            // A chunk whose Parse failed can leave Sema with no current context, which
            // MarkFunctionReferenced reads: lend the translation unit for the walk.
            const bool lendContext = sema->CurContext == nullptr;
            if (lendContext) sema->CurContext = ctx.getTranslationUnitDecl();
            struct ScopeReset
            {
                clang::Sema& sema; bool active; bool context;
                ~ScopeReset()
                {
                    if (active) sema.TUScope = nullptr;
                    if (context) sema.CurContext = nullptr;
                }
            } scopeReset{*sema, lendScope, lendContext};
            auto checkVTableDelete = [&](const clang::CXXRecordDecl* record) {
                if (record == nullptr || !record->hasDefinition()
                    || !record->getDefinition()->isDynamicClass())
                    return;
                const std::string text = ResolveVTableDelete(record, true);
                if (!text.empty() && vtableDeleteDiagnostic.empty())
                    vtableDeleteDiagnostic = text;
            };
            auto addRecord = [&](const clang::CXXRecordDecl* record, bool forVTable) {
                if (record == nullptr || !record->hasDefinition()) return;
                record = record->getDefinition();
                if (!forVTable)
                {
                    work.push_back(record->getDestructor());
                    return;
                }
                if (!record->isDynamicClass() || !vtableRecords.insert(record).second) return;
                const clang::CXXMethodDecl* key = ctx.getCurrentKeyFunction(record);
                const clang::FunctionDecl* keyDef = nullptr;
                if (key != nullptr && !key->isDefined(keyDef)) return;   // the library's vtable
                // A pure virtual is not odr-used (it has no body): marking it referenced makes
                // clang require its definition at end of TU.
                for (const clang::CXXMethodDecl* method : record->methods())
                    if (method->isVirtual() && !method->isPureVirtual()) work.push_back(method);
                // The vtable also holds the base members this record does not override.
                clang::CXXFinalOverriderMap overriders;
                record->getFinalOverriders(overriders);
                for (const auto& entry : overriders)
                    for (const auto& subobject : entry.second)
                        for (const clang::UniqueVirtualMethod& final : subobject.second)
                            if (final.Method != nullptr && final.Method->getParent() != record
                                && !final.Method->isPureVirtual())
                                work.push_back(final.Method);
            };
            // The callee whose recorded verdict failedCalleeDiagnostic returned.
            const clang::FunctionDecl* calleeSource = nullptr;
            auto failedCalleeDiagnostic = [&](const clang::FunctionDecl* function) {
                calleeSource = nullptr;
                if (function == nullptr) return std::string{};
                auto recorded = [&](const clang::FunctionDecl* callee) {
                    if (callee == nullptr) return std::string{};
                    if (auto bad = replayedPoison.find(BodyVerdictKey(callee));
                        bad != replayedPoison.end())
                        { calleeSource = callee; return bad->second; }
                    if (poisoned != nullptr)
                        if (auto bad = poisoned->find(callee); bad != poisoned->end())
                            { calleeSource = callee; return bad->second; }
                    if (causes != nullptr)
                        if (auto cause = causes->find(callee); cause != causes->end())
                            { calleeSource = callee; return cause->second; }
                    return std::string{};
                };
                if (function->getBody() != nullptr)
                {
                    CalleeWalk walk;
                    walk.TraverseStmt(function->getBody());
                    for (const clang::FunctionDecl* callee : walk.found)
                        if (std::string diagnostic = recorded(callee); !diagnostic.empty())
                            return diagnostic;
                }
                const clang::FunctionDecl* pattern = function->getTemplateInstantiationPattern();
                const auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(
                    function->getDeclContext());
                if (pattern == nullptr || pattern->getBody() == nullptr || record == nullptr)
                    return std::string{};
                CalleeWalk walk;
                walk.TraverseStmt(pattern->getBody());
                for (const clang::FunctionDecl* patternCallee : walk.found)
                    for (const clang::CXXMethodDecl* callee : record->methods())
                        if (const clang::FunctionDecl* source =
                                callee->getInstantiatedFromMemberFunction();
                            source != nullptr
                            && source->getCanonicalDecl() == patternCallee->getCanonicalDecl())
                            if (std::string diagnostic = recorded(callee);
                                !diagnostic.empty())
                                return diagnostic;
                return std::string{};
            };
            while (!work.empty())
            {
                const clang::FunctionDecl* next = work.back();
                work.pop_back();
                const clang::FunctionDecl* definition = nullptr;
                if (next == nullptr) continue;
                if (auto bad = replayedPoison.find(BodyVerdictKey(next)); bad != replayedPoison.end())
                {
                    if (failure.empty()) failure = next->getQualifiedNameAsString();
                    if (poisonDiagnostic.empty())
                    {
                        poisonDiagnostic = bad->second;
                        poisonSource = next;
                    }
                    if (poisonedDecl == nullptr) poisonedDecl = next;
                    continue;
                }
                if (poisoned != nullptr)
                    if (auto bad = poisoned->find(next); bad != poisoned->end())
                    {
                        if (failure.empty()) failure = next->getQualifiedNameAsString();
                        if (poisonDiagnostic.empty())
                        {
                            poisonDiagnostic = bad->second;
                            poisonSource = next;
                        }
                        if (poisonedDecl == nullptr) poisonedDecl = next;
                        continue;
                    }
                clang::DiagnosticErrorTrap trap(sema->getDiagnostics());
                sema->MarkFunctionReferenced(next->getLocation(),
                                             const_cast<clang::FunctionDecl*>(next));
                sema->PerformPendingInstantiations();
                if (trap.hasErrorOccurred())
                {
                    if (poisonDiagnostic.empty())
                    {
                        poisonDiagnostic = failedCalleeDiagnostic(next);
                        poisonSource = calleeSource;
                    }
                    if (failure.empty()) failure = next->getQualifiedNameAsString();
                    continue;
                }
                // An instantiation that failed in an earlier check stays invalid; its trap fired then.
                if (next->isInvalidDecl())
                {
                    if (failure.empty()) failure = next->getQualifiedNameAsString();
                    if (poisonDiagnostic.empty() && poisoned != nullptr)
                        if (auto bad = poisoned->find(next); bad != poisoned->end())
                            { poisonDiagnostic = bad->second; poisonSource = next; }
                    if (poisonDiagnostic.empty() && causes != nullptr)
                        if (auto cause = causes->find(next); cause != causes->end())
                            { poisonDiagnostic = cause->second; poisonSource = next; }
                    if (poisonDiagnostic.empty())
                    {
                        poisonDiagnostic = failedCalleeDiagnostic(next);
                        poisonSource = calleeSource;
                    }
                    continue;
                }
                if (!next->isDefined(definition)) continue;
                auto* target = const_cast<clang::FunctionDecl*>(definition);
                if (bodies.count(target) != 0 && ParseOne(target, failure)) ++parsed;
                if (!walked.insert(target).second) continue;
                walkedNow.push_back(target);
                if (clang::Stmt* body = target->getBody())
                {
                    CalleeWalk walk;
                    walk.TraverseStmt(body);
                    // Error nodes mean clang diagnosed this body earlier, where no check listened.
                    if (walk.recovery)
                    {
                        if (failure.empty()) failure = target->getQualifiedNameAsString();
                        if (poisonDiagnostic.empty() && poisoned != nullptr)
                            if (auto bad = poisoned->find(target); bad != poisoned->end())
                                { poisonDiagnostic = bad->second; poisonSource = target; }
                        if (poisonDiagnostic.empty() && causes != nullptr)
                            if (auto cause = causes->find(target); cause != causes->end())
                                { poisonDiagnostic = cause->second; poisonSource = target; }
                        continue;
                    }
                    work.insert(work.end(), walk.found.begin(), walk.found.end());
                    // CodeGen finds an in-class definition through its record; any other reached
                    // definition is shown up front, or the demand closure adds it a round later.
                    if (!llvm::isa<clang::CXXRecordDecl>(target->getLexicalDeclContext())
                        && !target->isDependentContext() && !target->isInvalidDecl())
                        addNow.push_back(target);
                    // A variable that body names must be shown to CodeGen, or it stays external.
                    for (clang::VarDecl* var : walk.storage)
                        if (clang::VarDecl* def = var->getDefinition(); def != nullptr && plan != nullptr)
                            plan->Add(def);
                    for (const clang::CXXRecordDecl* record : walk.constructed)
                    {
                        checkVTableDelete(record);
                        addRecord(record, true);
                    }
                }
                if (const auto* ctor = llvm::dyn_cast<clang::CXXConstructorDecl>(target))
                {
                    for (const clang::CXXCtorInitializer* init : ctor->inits())
                    {
                        CalleeWalk inits;
                        inits.TraverseStmt(init->getInit());
                        work.insert(work.end(), inits.found.begin(), inits.found.end());
                        if (inits.recovery && failure.empty())
                            failure = target->getQualifiedNameAsString();
                        if (inits.recovery && poisonDiagnostic.empty() && causes != nullptr)
                            if (auto cause = causes->find(target); cause != causes->end())
                                { poisonDiagnostic = cause->second; poisonSource = target; }
                    }
                    addRecord(ctor->getParent(), true);
                    // A constructor's EH cleanups destroy the subobjects it already built, and
                    // [class.base.init] makes those destructors potentially invoked anyway.
                    if (!ctor->isDelegatingConstructor())
                    {
                        const clang::CXXRecordDecl* record = ctor->getParent();
                        for (const clang::CXXBaseSpecifier& base : record->bases())
                        {
                            const clang::CXXRecordDecl* baseRecord =
                                base.getType()->getAsCXXRecordDecl();
                            checkVTableDelete(baseRecord);
                            addRecord(baseRecord, false);
                        }
                        // Variant members are never destroyed implicitly: a union (named or
                        // anonymous) does not odr-use its members' destructors.
                        if (!record->isUnion())
                            for (const clang::FieldDecl* field : record->fields())
                            {
                                const clang::CXXRecordDecl* fieldRecord = ctx.getBaseElementType(
                                    field->getType())->getAsCXXRecordDecl();
                                checkVTableDelete(fieldRecord);
                                addRecord(fieldRecord, false);
                            }
                    }
                }
                if (const auto* dtor = llvm::dyn_cast<clang::CXXDestructorDecl>(target))
                {
                    const clang::CXXRecordDecl* record = dtor->getParent();
                    addRecord(record, true);
                    for (const clang::CXXBaseSpecifier& base : record->bases())
                        addRecord(base.getType()->getAsCXXRecordDecl(), false);
                    if (!record->isUnion())
                        for (const clang::FieldDecl* field : record->fields())
                            addRecord(ctx.getBaseElementType(field->getType())->getAsCXXRecordDecl(),
                                      false);
                }
            }
            if (!failure.empty())
                for (const clang::FunctionDecl* fd : walkedNow) walked.erase(fd);
            else if (plan != nullptr)
                for (clang::FunctionDecl* fd : addNow) plan->Add(fd);
            ResolveUsedVTableDeletes();
            return parsed;
        }

        /*
         * Sema normally picks operator delete while finishing a virtual destructor body. Check
         * skipped definitions with class-specific deletes without replaying those bodies; the
         * VTablesUsed pass also covers the used-vtable case where CodeGen needs the selection.
         */
        void ResolveUsedVTableDeletes()
        {
            if (sema == nullptr) return;
            std::vector<clang::CXXDestructorDecl*> pending;
            std::unordered_set<clang::CXXDestructorDecl*> queued;
            auto queue = [&](clang::CXXDestructorDecl* dtor)
            {
                if (queued.insert(dtor).second) pending.push_back(dtor);
            };
            for (const auto& entry : sema->VTablesUsed)
            {
                const clang::CXXRecordDecl* def = entry.first->getDefinition();
                if (def == nullptr || def->isDependentContext() || def->isInvalidDecl()) continue;
                clang::CXXDestructorDecl* dtor = def->getDestructor();
                const clang::FunctionDecl* body = nullptr;
                if (dtor != nullptr && dtor->isVirtual() && !dtor->isDeleted()
                    && dtor->getOperatorDelete() == nullptr && dtor->isDefined(body)
                    && (body->hasSkippedBody()
                        || bodies.count(const_cast<clang::FunctionDecl*>(body)) != 0)
                    && !body->isInvalidDecl())
                    queue(dtor);
            }
            for (clang::CXXDestructorDecl* dtor : skippedVirtualDtors)
            {
                const clang::FunctionDecl* body = nullptr;
                if (dtor != nullptr && !dtor->isInvalidDecl() && !dtor->isDeleted()
                    && dtor->getOperatorDelete() == nullptr
                    && HasClassSpecificDelete(dtor->getParent())
                    && dtor->isDefined(body)
                    && (body->hasSkippedBody()
                        || bodies.count(const_cast<clang::FunctionDecl*>(body)) != 0)
                    && !body->isInvalidDecl())
                    queue(dtor);
            }
            // CheckDestructor may mark more vtables used; never mutate the map mid-walk.
            for (clang::CXXDestructorDecl* dtor : pending)
            {
                std::string text = ResolveVTableDelete(dtor->getParent());
                if (text.empty()) continue;
                if (vtableDeleteDiagnostic.empty()) vtableDeleteDiagnostic = std::move(text);
            }
        }
    };

    struct ContainsErrors : clang::RecursiveASTVisitor<ContainsErrors>
    {
        bool found = false;
        bool VisitExpr(clang::Expr* expr)
        {
            if (expr->containsErrors()) found = true;
            return !found;
        }
    };

    /*
     * First consumer in the Interpreter's chain, so it runs before CodeGen. It records every decl
     * Sema announces while a sink is attached, and it neutralizes a generated request helper
     * (a "__cflat_" ODR-use) that holds error nodes without an error: a member whose body failed
     * to instantiate in an earlier chunk stays invalid, and a later use of it is silent but
     * cannot be lowered. The helper only exists to force instantiation, so dropping its
     * initializer or body loses nothing.
     */
    class ChunkConsumer : public clang::ASTConsumer
    {
    public:
        std::vector<clang::Decl*>* sink = nullptr;
        // Always on: every announced decl, whoever triggered it (a chunk or the extractor's own
        // instantiations), is a candidate for the group's demand pass.
        cflat_cinterop::CxxDemandPlan* plan = nullptr;
        clang::ASTContext* context = nullptr;
        std::vector<std::string> neutralized;
        std::unordered_map<const clang::FunctionDecl*, std::string>* poisoned = nullptr;
        const std::unordered_map<const clang::FunctionDecl*, std::string>* causes = nullptr;

        bool HandleTopLevelDecl(clang::DeclGroupRef group) override
        {
            for (clang::Decl* decl : group)
            {
                Neutralize(decl);
                if (sink != nullptr) sink->push_back(decl);
                // Functions and variables only: a namespace or linkage block would hand every
                // strong definition inside it; chunks hand those through their own harvest.
                if (plan != nullptr
                    && (llvm::isa<clang::FunctionDecl>(decl) || llvm::isa<clang::VarDecl>(decl)))
                    plan->Add(decl);
            }
            return true;
        }

        LazyBodies* lazyBodies = nullptr;
        bool shouldSkipFunctionBody(clang::Decl* decl) override
        {
            return lazyBodies != nullptr && lazyBodies->Skip(decl);
        }

        // Runs ahead of the Interpreter's CodeGen in the chain (see LazyBodies).
        void HandleTranslationUnit(clang::ASTContext&) override
        {
            if (lazyBodies != nullptr) lazyBodies->ResolveUsedVTableDeletes();
        }

        // An implicitly instantiated static data member never reaches HandleTopLevelDecl; the
        // demand pass still needs it to emit the storage a request ODR-uses.
        void HandleCXXStaticMemberVarInstantiation(clang::VarDecl* var) override
        {
            if (sink != nullptr) sink->push_back(var);
            if (plan != nullptr) plan->Add(var);
        }

    private:
        // Error nodes in a statement tree. An Expr's containsErrors() already covers its
        // subexpressions, so only statements are descended.
        static bool StmtHasErrors(const clang::Stmt* stmt)
        {
            if (stmt == nullptr) return false;
            if (const auto* expr = llvm::dyn_cast<clang::Expr>(stmt)) return expr->containsErrors();
            for (const clang::Stmt* child : stmt->children())
                if (StmtHasErrors(child)) return true;
            return false;
        }

        /*
         * An instantiated body can come out with error nodes and NO error diagnostic (clang
         * instantiated it under a SFINAE trap, or an earlier chunk's rollback kept it). CodeGen
         * then raises "cannot compile this l-value expression yet", drops the PTU's module, and
         * the Interpreter dereferences the null module. Empty the body before CodeGen sees it and
         * poison it, so every later body that reaches it is refused instead of calling nothing.
         */
        void EmptyErroneousInstantiation(clang::Decl* decl)
        {
            auto* function = llvm::dyn_cast<clang::FunctionDecl>(decl);
            if (function == nullptr || context == nullptr
                || !function->doesThisDeclarationHaveABody()
                || function->getTemplateInstantiationPattern() == nullptr
                || !StmtHasErrors(function->getBody()))
                return;
            function->setBody(clang::CompoundStmt::CreateEmpty(*context, /*NumStmts*/ 0,
                                                               /*HasFPFeatures*/ false));
            if (poisoned != nullptr)
            {
                std::string reason = "clang reported an error inside the body it generated for '"
                    + function->getQualifiedNameAsString() + "'";
                if (causes != nullptr)
                    if (auto cause = causes->find(function); cause != causes->end())
                        reason += "\n" + cause->second;
                poisoned->emplace(function, reason);
            }
            neutralized.push_back(function->getQualifiedNameAsString());
        }

        // Only a body over an incomplete CFlat record (or a generated `__cflat_` helper, always
        // scanned) can reach one of its broken instantiations; other bodies skip the scan.
        static bool MentionsIncompleteCflatRecord(const clang::FunctionDecl* function)
        {
            if (const clang::TemplateArgumentList* args =
                    function->getTemplateSpecializationArgs())
                if (IncompleteCflatRecordIn(args->asArray(), 0) != nullptr) return true;
            for (const clang::DeclContext* scope = function->getDeclContext(); scope != nullptr;
                 scope = scope->getParent())
                if (const auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(scope))
                    if (IncompleteCflatRecordIn(spec->getTemplateArgs().asArray(), 0) != nullptr)
                        return true;
            return false;
        }

        // First record, among the types a body names, that is invalid over an incomplete CFlat record.
        struct InvalidRecordUse : clang::RecursiveASTVisitor<InvalidRecordUse>
        {
            const clang::CXXRecordDecl* invalid = nullptr;
            const clang::CXXRecordDecl* incomplete = nullptr;
            void Check(clang::QualType type)
            {
                if (invalid != nullptr) return;
                incomplete = InvalidOverIncompleteCflatRecord(type);
                if (incomplete != nullptr)
                    invalid = StripIndirection(type)->getAsCXXRecordDecl();
            }
            bool VisitExpr(clang::Expr* expr)
            {
                Check(expr->getType());
                return invalid == nullptr;
            }
            bool VisitValueDecl(clang::ValueDecl* value)
            {
                Check(value->getType());
                return invalid == nullptr;
            }
        };

        /*
         * Under a SFINAE trap, instantiating a node or value record over an incomplete CFlat
         * record (std::list's __list_node<Leaf>) marks it invalid with no error counted. A body
         * using it then reaches CodeGen, whose layout query asserts or crashes. Empty and poison
         * that body, and report the incomplete record so this chunk fails before CodeGen runs.
         */
        void RefuseInvalidRecordUse(clang::Decl* decl)
        {
            auto* function = llvm::dyn_cast<clang::FunctionDecl>(decl);
            if (function == nullptr || context == nullptr
                || !function->doesThisDeclarationHaveABody())
                return;
            const clang::IdentifierInfo* id = function->getIdentifier();
            const bool helper = id != nullptr && id->getName().starts_with("__cflat_");
            if (!helper && !MentionsIncompleteCflatRecord(function)) return;
            InvalidRecordUse scan;
            for (const clang::ParmVarDecl* param : function->parameters())
                scan.Check(param->getType());
            scan.Check(function->getReturnType());
            if (scan.invalid == nullptr) scan.TraverseStmt(function->getBody());
            if (scan.invalid == nullptr) return;
            const std::string name = function->getQualifiedNameAsString();
            const std::string incomplete = scan.incomplete->getQualifiedNameAsString();
            function->setBody(clang::CompoundStmt::CreateEmpty(*context, /*NumStmts*/ 0,
                                                               /*HasFPFeatures*/ false));
            if (poisoned != nullptr)
                poisoned->emplace(function, std::format(
                    "the body clang generated for '{}' uses '{}', which is invalid because "
                    "'{}' is incomplete", name, scan.invalid->getQualifiedNameAsString(),
                    incomplete));
            neutralized.push_back(name);
            clang::DiagnosticsEngine& diagnostics = context->getDiagnostics();
            const unsigned diagId = diagnostics.getCustomDiagID(clang::DiagnosticsEngine::Error,
                "incomplete type '%0' used in the definition of '%1'");
            clang::SourceLocation where = function->getPointOfInstantiation();
            if (where.isInvalid()) where = function->getLocation();
            diagnostics.Report(where, diagId) << incomplete << name;
        }

        void Neutralize(clang::Decl* decl)
        {
            // First, so a body with error nodes over an invalid record still reports it.
            RefuseInvalidRecordUse(decl);
            EmptyErroneousInstantiation(decl);
            auto* named = llvm::dyn_cast<clang::NamedDecl>(decl);
            const clang::IdentifierInfo* id = named != nullptr ? named->getIdentifier() : nullptr;
            if (id == nullptr || context == nullptr || !id->getName().starts_with("__cflat_"))
                return;
            if (auto* var = llvm::dyn_cast<clang::VarDecl>(decl))
            {
                if (var->getInit() != nullptr && var->getInit()->containsErrors())
                {
                    var->setInit(nullptr);
                    neutralized.push_back(var->getNameAsString());
                }
                return;
            }
            auto* function = llvm::dyn_cast<clang::FunctionDecl>(decl);
            if (function == nullptr || !function->doesThisDeclarationHaveABody()) return;
            ContainsErrors scan;
            scan.TraverseStmt(function->getBody());
            if (!scan.found) return;
            function->setBody(clang::CompoundStmt::CreateEmpty(*context, /*NumStmts*/ 0,
                                                               /*HasFPFeatures*/ false));
            neutralized.push_back(function->getNameAsString());
        }
    };

    // The Interpreter's consumer is a MultiplexConsumer with no public way to add one; its
    // list is protected, so reach it through a derived accessor.
    struct MultiplexAccess : clang::MultiplexConsumer
    {
        static std::vector<std::unique_ptr<clang::ASTConsumer>>& ListOf(
            clang::MultiplexConsumer& consumer)
        {
            return static_cast<MultiplexAccess&>(consumer).Consumers;
        }
    };

    /*
     * Sema hands CodeGen an instantiated static data member the moment it instantiates it, with
     * no error check in between. An explicit instantiation over an incomplete CFlat record (e.g.
     * a deque's `_Block_size = sizeof(T) ...`) yields a broken one, and emitting it crashes.
     * The Interpreter's consumers sit behind this guard, which drops such members.
     */
    class StaticMemberGuard : public clang::MultiplexConsumer
    {
        clang::DiagnosticsEngine& diagnostics_;
        std::unordered_map<const clang::VarDecl*, std::string>& failedInitializers_;
    public:
        StaticMemberGuard(std::vector<std::unique_ptr<clang::ASTConsumer>> consumers,
                          clang::DiagnosticsEngine& diagnostics,
                          std::unordered_map<const clang::VarDecl*, std::string>& failures)
            : clang::MultiplexConsumer(std::move(consumers)), diagnostics_(diagnostics),
              failedInitializers_(failures) {}

        void HandleCXXStaticMemberVarInstantiation(clang::VarDecl* var) override
        {
            const bool brokenInit = var->getInit() != nullptr && var->getInit()->containsErrors();
            if (!var->isInvalidDecl() && !brokenInit)
            {
                clang::MultiplexConsumer::HandleCXXStaticMemberVarInstantiation(var);
                return;
            }
            std::string failure;
            if (brokenInit)
                if (auto* capture = dynamic_cast<CountingDiagnosticConsumer*>(
                        diagnostics_.getClient()); capture != nullptr)
                    failure = capture->allText;
            if (failure.empty())
                failure = "initializer of '" + var->getQualifiedNameAsString()
                    + "' failed to instantiate";
            failedInitializers_[var] = std::move(failure);
            // A surviving use still takes its address. Without an initializer that is a plain
            // external declaration, not a constant CodeGen cannot evaluate.
            if (var->getInit() != nullptr) var->setInit(nullptr);
        }
    };

    std::string ErrorText(llvm::Error error)
    {
        return llvm::toString(std::move(error));
    }

    /*
     * The file a plain `#include "x"` / `#include <x>` line names, resolved the way the group's
     * preprocessor resolves an include written in an incremental input (no includer file: search
     * paths only, plus the main file's directory when it has one). Null when it does not resolve.
     */
    clang::OptionalFileEntryRef ResolveIncludeLine(clang::Preprocessor& pp, std::string_view line)
    {
        if (!line.starts_with("#include")) return std::nullopt;
        size_t open = line.find_first_not_of(" \t", 8);
        if (open == std::string_view::npos || (line[open] != '"' && line[open] != '<'))
            return std::nullopt;
        const bool angled = line[open] == '<';
        const size_t close = line.find(angled ? '>' : '"', open + 1);
        if (close == std::string_view::npos || close == open + 1) return std::nullopt;
        clang::SourceManager& sources = pp.getSourceManager();
        llvm::SmallVector<std::pair<clang::OptionalFileEntryRef, clang::DirectoryEntryRef>, 1>
            includers;
        if (auto main = sources.getFileEntryRefForID(sources.getMainFileID()))
            if (auto cwd = pp.getFileManager().getOptionalDirectoryRef("."))
                includers.push_back({*main, *cwd});
        clang::ConstSearchDirIterator curDir = nullptr;
        return pp.getHeaderSearchInfo().LookupFile(
            line.substr(open + 1, close - open - 1), clang::SourceLocation(), angled, nullptr,
            &curDir, includers, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    }

    /*
     * `text` without the `#include` lines whose header this Interpreter already included, under
     * any spelling or transitively. One group is one TU: a guarded header made a re-include a
     * no-op anyway; an unguarded one (per-group statics) redeclared every entity, and whichever
     * redeclaration a later body bound decided cold vs warm-replay results.
     * Only an include-only prelude (what CFlat generates) is filtered: any other directive
     * (#if, #define, #undef, #pragma, ...) can make an include inactive or give a re-include
     * different meaning (X-macros), so such a prelude is returned unchanged for clang to run.
     */
    std::string UnseenIncludeLines(clang::Preprocessor& pp, const std::string& text)
    {
        for (size_t pos = 0; pos < text.size();)
        {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            const std::string_view line(text.data() + pos, end - pos);
            pos = end + 1;
            if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
            // Exactly `#include "x"` / `#include <x>` and nothing after it: a trailing comment
            // opener or a `\` splice could turn the next physical line into comment text.
            if (!line.starts_with("#include")) return text;
            const size_t open = line.find_first_not_of(" \t", 8);
            if (open == std::string_view::npos || (line[open] != '"' && line[open] != '<'))
                return text;
            const size_t close = line.find(line[open] == '<' ? '>' : '"', open + 1);
            if (close == std::string_view::npos
                || line.find_first_not_of(" \t\r", close + 1) != std::string_view::npos)
                return text;
        }
        std::string result;
        llvm::SmallPtrSet<const clang::FileEntry*, 4> taken;   // repeats within `text`
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            const std::string_view line(text.data() + pos, end - pos);
            pos = end + 1;
            if (line.empty()) continue;
            if (auto file = ResolveIncludeLine(pp, line))
                if (pp.alreadyIncluded(*file) || !taken.insert(&file->getFileEntry()).second)
                    continue;
            result.append(line);
            result += '\n';
        }
        return result;
    }

    std::vector<std::string> InterpreterArgs(const std::vector<std::string>& args)
    {
        std::vector<std::string> result;
        result.reserve(args.size());
        for (size_t i = 0; i < args.size(); ++i)
        {
            if (args[i] == "-fsyntax-only") continue;
            if (args[i] == "-x" && i + 1 < args.size())
            {
                ++i;
                continue;
            }
            // -Xclang pairs stay: the driver forwards them to cc1, where cc1-only flags belong.
            result.push_back(args[i]);
        }
        return result;
    }

    /*
     * A cc1-only flag that reaches the driver without -Xclang is unknown to it and dropped - but
     * the driver first ranks every option spelling for a "did you mean" hint, ~0.3 ms per flag.
     * Drop them here with the driver's own table and visibility. That error also skipped the
     * default config-file search, so --no-default-config keeps the driver's input identical.
     */
    void DropDriverUnknownArgs(std::vector<std::string>& args)
    {
        std::vector<const char*> argv;
        argv.reserve(args.size());
        for (const std::string& arg : args) argv.push_back(arg.c_str());
        unsigned missingIndex = 0, missingCount = 0;
        const llvm::opt::InputArgList parsed = clang::getDriverOptTable().ParseArgs(
            argv, missingIndex, missingCount, llvm::opt::Visibility(clang::options::ClangOption));
        std::vector<char> unknown(args.size(), 0);
        bool any = false;
        for (const llvm::opt::Arg* arg : parsed.filtered(clang::options::OPT_UNKNOWN))
            if (arg->getIndex() < unknown.size()) { unknown[arg->getIndex()] = 1; any = true; }
        if (!any) return;
        std::vector<std::string> kept;
        kept.reserve(args.size() + 1);
        for (size_t i = 0; i < args.size(); ++i)
            if (unknown[i] == 0) kept.push_back(std::move(args[i]));
        kept.push_back("--no-default-config");
        args = std::move(kept);
    }

    bool MergeBitcode(const std::string& first, const std::string& second,
                      std::string& merged)
    {
        llvm::LLVMContext context;
        auto left = llvm::parseBitcodeFile(llvm::MemoryBufferRef(first, "cflat-cxx-left"),
                                           context);
        auto right = llvm::parseBitcodeFile(llvm::MemoryBufferRef(second, "cflat-cxx-right"),
                                            context);
        if (!left || !right) return false;
        llvm::Linker linker(*left.get());
        if (linker.linkInModule(std::move(*right), llvm::Linker::OverrideFromSrc)) return false;
        llvm::raw_string_ostream stream(merged);
        llvm::WriteBitcodeToFile(*left.get(), stream);
        stream.flush();
        return true;
    }

    std::string SerializeModule(llvm::Module& module)
    {
        std::string result;
        llvm::raw_string_ostream stream(result);
        llvm::WriteBitcodeToFile(module, stream);
        stream.flush();
        return result;
    }

    /*
     * TU state a parse leaves outside its own partial TU, which a failed Parse's CleanUpPTU does
     * not take back: Sema instantiations and specializations, implicit members and definitions,
     * used marks, declarations in a namespace or class, entered files and #define / #undef.
     * Each counts one event; a parse with none left only TU-level decls of its own PTU.
     */
    struct TuStateEvents
    {
        uint64_t count = 0;
        clang::ASTContext* context = nullptr;
        // A TU-level declaration of the PTU being parsed: a failed Parse drops it again.
        bool OwnTopLevel(const clang::Decl* decl) const
        {
            return decl != nullptr && context != nullptr
                && decl->getDeclContext()->getRedeclContext()->isTranslationUnit()
                && decl->getTranslationUnitDecl() == context->getTranslationUnitDecl();
        }
    };

    // Sema's own hooks (CompletedImplicitDefinition, ...) go to the consumer's listener, not
    // this one; the used mark that triggers each implicit definition still reaches it.
    class TuStateListener : public clang::ASTMutationListener
    {
        TuStateEvents& events_;
        void Bump() { ++events_.count; }
    public:
        explicit TuStateListener(TuStateEvents& events) : events_(events) {}
        void CompletedTagDefinition(const clang::TagDecl* d) override
        { if (!events_.OwnTopLevel(d)) Bump(); }
        void AddedVisibleDecl(const clang::DeclContext* dc, const clang::Decl* d) override
        { if (!dc->getRedeclContext()->isTranslationUnit() || !events_.OwnTopLevel(d)) Bump(); }
        void AddedCXXImplicitMember(const clang::CXXRecordDecl*, const clang::Decl*) override { Bump(); }
        void AddedCXXTemplateSpecialization(const clang::ClassTemplateDecl*,
                                            const clang::ClassTemplateSpecializationDecl*) override
        { Bump(); }
        void AddedCXXTemplateSpecialization(const clang::VarTemplateDecl*,
                                            const clang::VarTemplateSpecializationDecl*) override
        { Bump(); }
        void AddedCXXTemplateSpecialization(const clang::FunctionTemplateDecl*,
                                            const clang::FunctionDecl*) override
        { Bump(); }
        void ResolvedExceptionSpec(const clang::FunctionDecl*) override { Bump(); }
        void DeducedReturnType(const clang::FunctionDecl*, clang::QualType) override { Bump(); }
        void ResolvedOperatorDelete(const clang::CXXDestructorDecl*, const clang::FunctionDecl*,
                                    clang::Expr*) override { Bump(); }
        void ResolvedOperatorGlobDelete(const clang::CXXDestructorDecl*,
                                        const clang::FunctionDecl*) override { Bump(); }
        void ResolvedOperatorArrayDelete(const clang::CXXDestructorDecl*,
                                         const clang::FunctionDecl*) override { Bump(); }
        void ResolvedOperatorGlobArrayDelete(const clang::CXXDestructorDecl*,
                                             const clang::FunctionDecl*) override { Bump(); }
        void CompletedImplicitDefinition(const clang::FunctionDecl*) override { Bump(); }
        void InstantiationRequested(const clang::ValueDecl*) override { Bump(); }
        void VariableDefinitionInstantiated(const clang::VarDecl*) override { Bump(); }
        void FunctionDefinitionInstantiated(const clang::FunctionDecl*) override { Bump(); }
        void DefaultArgumentInstantiated(const clang::ParmVarDecl*) override { Bump(); }
        void DefaultMemberInitializerInstantiated(const clang::FieldDecl*) override { Bump(); }
        void DeclarationMarkedUsed(const clang::Decl* d) override
        { if (!events_.OwnTopLevel(d)) Bump(); }
        void RedefinedHiddenDefinition(const clang::NamedDecl*, clang::Module*) override { Bump(); }
        void AddedAttributeToRecord(const clang::Attr*, const clang::RecordDecl*) override { Bump(); }
        void AddedManglingNumber(const clang::Decl*, unsigned) override { Bump(); }
        void AddedStaticLocalNumbers(const clang::Decl*, unsigned) override { Bump(); }
        void AddedAnonymousNamespace(const clang::TranslationUnitDecl*,
                                     clang::NamespaceDecl*) override { Bump(); }
    };

    // Every code synthesis Sema starts (instantiation, deduction, constraint check) but the
    // memoization of an already complete specialization.
    class TuStateInstantiations : public clang::TemplateInstantiationCallback
    {
        TuStateEvents& events_;
    public:
        explicit TuStateInstantiations(TuStateEvents& events) : events_(events) {}
        void initialize(const clang::Sema&) override {}
        void finalize(const clang::Sema&) override {}
        void atTemplateBegin(const clang::Sema&,
                             const clang::Sema::CodeSynthesisContext& inst) override
        {
            if (inst.Kind != clang::Sema::CodeSynthesisContext::Memoization) ++events_.count;
        }
        void atTemplateEnd(const clang::Sema&, const clang::Sema::CodeSynthesisContext&) override {}
    };

    class TuStateDirectives : public clang::PPCallbacks
    {
        TuStateEvents& events_;
        clang::SourceManager& sm_;
    public:
        TuStateDirectives(TuStateEvents& events, clang::SourceManager& sm)
            : events_(events), sm_(sm) {}
        // A header (not chunk text, input_line_N) entered: its guard or #pragma once now holds.
        void FileChanged(clang::SourceLocation loc, FileChangeReason reason,
                         clang::SrcMgr::CharacteristicKind, clang::FileID) override
        {
            if (reason == EnterFile && LocInHeaderFile(sm_, loc))
                ++events_.count;
        }
        void MacroDefined(const clang::Token&, const clang::MacroDirective*) override
        { ++events_.count; }
        void MacroUndefined(const clang::Token&, const clang::MacroDefinition&,
                            const clang::MacroDirective*) override
        { ++events_.count; }
    };
}

struct CxxIncrementalGroup::Impl
{
    // Before the interpreter: its Sema and Preprocessor hold callbacks that write here.
    TuStateEvents stateEvents;
    std::unique_ptr<TuStateListener> stateListener;
    bool stateTracked = false;
    bool lastRequestLeftState = true;
    std::unique_ptr<clang::Interpreter> interpreter;
    clang::TranslationUnitDecl* headerRoot = nullptr;
    llvm::Module* headerModule = nullptr;
    std::vector<std::string> includedFiles;
    std::vector<clang::FileID> includedFileIds;   // parallel to includedFiles
    IncludeGraph includeGraph;
    DependencyMacroLayer macroLayer;
    // Files reached from a request's include roots, per roots; valid while the graph's version holds.
    struct Reach
    {
        uint64_t version = 0;
        bool ok = false;
        std::unordered_set<const clang::FileEntry*> reached;
    };
    std::unordered_map<std::string, Reach> reachMemo;
    std::unordered_set<std::string> prefixSources;
    bool verbose = false;
    std::unordered_map<std::string, cflat_cinterop::ExtractResult> wrapperResults;
    std::unordered_map<std::string, cflat_cinterop::ExtractResult> typeResults;
    std::unordered_map<std::string, clang::TranslationUnitDecl*> typeRoots;
    // Include preludes already committed as their own chunk, with the root they produced.
    std::unordered_map<std::string, std::vector<clang::TranslationUnitDecl*>> preludeRoots;
    std::function<std::vector<std::string>()> importLineIncludes;
    ChunkConsumer* announcer = nullptr;   // owned by the Interpreter's consumer chain
    unsigned wrapperRenames = 0;
    // Specializations whose bodies were emptied after a failed instantiation, with the reason.
    std::unordered_map<const clang::FunctionDecl*, std::string> poisoned;
    // Per failed instantiation, the clang error group (error plus notes) that named it.
    std::unordered_map<const clang::FunctionDecl*, std::string> causes;
    // FailureKeys of the newest CheckDemand's refusal: its own error groups, or the stored keys
    // of the poisoned body it reached.
    std::vector<std::string> lastCheckKeys;
    std::string failureScope;
    std::unordered_map<const clang::VarDecl*, std::string> failedStaticInitializers;
    // Every error and note the newest ParseRequest reported, across its recovery attempts.
    std::string lastDiagnostics;
    // lastDiagnostics split per error group (an error with its notes), same order.
    std::vector<CxxIncrementalGroup::DiagnosticGroup> lastDiagnosticGroups;
    void AppendDiagnosticGroups(const std::vector<CxxIncrementalGroup::DiagnosticGroup>& groups)
    {
        lastDiagnosticGroups.insert(lastDiagnosticGroups.end(), groups.begin(), groups.end());
    }
    std::set<std::pair<std::string, unsigned>> lastErrorInputLocations;
    std::unordered_map<std::string, unsigned> lastInputBufferLineCounts;
    bool lastErrorsAllInInput = false;
    // Linkage symbols of body-refused constructors the newest ParseRequest / CheckDemand selected.
    std::vector<std::string> refusedConstructors;

    void NoteRefusedConstructor(const clang::FunctionDecl* function)
    {
        const auto* ctor = llvm::dyn_cast_or_null<clang::CXXConstructorDecl>(function);
        if (ctor == nullptr || poisoned.find(ctor) == poisoned.end()) return;
        std::string symbol = ConstructorLinkageSymbol(ctor);
        if (std::find(refusedConstructors.begin(), refusedConstructors.end(), symbol)
            == refusedConstructors.end())
            refusedConstructors.push_back(std::move(symbol));
    }

    // The cause of the first poisoned constructor a `__cflat_` helper constructs, else empty.
    std::string SelectedPoisonedConstructor(clang::Decl* decl)
    {
        // An `extern "C"` wrapper is announced inside its linkage block.
        if (auto* linkage = llvm::dyn_cast<clang::LinkageSpecDecl>(decl))
        {
            for (clang::Decl* inner : linkage->decls())
                if (std::string cause = SelectedPoisonedConstructor(inner); !cause.empty())
                    return cause;
            return {};
        }
        auto* function = llvm::dyn_cast<clang::FunctionDecl>(decl);
        if (function == nullptr || !function->doesThisDeclarationHaveABody()
            || function->getIdentifier() == nullptr
            || !function->getIdentifier()->getName().starts_with("__cflat_"))
            return {};
        ConstructedWalk walk;
        walk.TraverseStmt(function->getBody());
        for (const clang::CXXConstructorDecl* ctor : walk.found)
            if (auto bad = poisoned.find(ctor); bad != poisoned.end())
            {
                NoteRefusedConstructor(ctor);
                return bad->second;
            }
        return {};
    }
    bool headerHadDiagnostics = false;
    // Everything a definitions harvest would have handed CodeGen, for the one demand pass.
    cflat_cinterop::CxxDemandPlan plan;
    std::vector<std::string> demandChunkSources;
    // Highest stored order replayed into this interpreter (NoteReplayedDemandOrder).
    uint64_t demandChunkHighestOrder = 0;
    bool demandHeaderHarvested = false;
    // Free-operator candidates per header TU root (ExtractRequest::operatorIndex).
    std::unordered_map<const clang::Decl*, std::vector<clang::Decl*>> operatorIndex;
    // Header records whose special members the harvest deferred (ExtractRequest).
    std::unordered_map<std::string, const clang::CXXRecordDecl*> specialMemberRecords;
    LazyBodies lazy;

    ~Impl()
    {
        if (stateTracked && interpreter != nullptr)
            interpreter->getCompilerInstance()->getASTContext().setASTMutationListener(nullptr);
        if (headerHadDiagnostics && interpreter != nullptr)
        {
            // Clang CodeGeneratorImpl asserts on deferred inline members after a failed header
            // parse; DiagnosticScope has reset the error state, so only this path must leak it.
            (void)interpreter.release();
        }
    }
};

CxxIncrementalGroup::CxxIncrementalGroup(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl))
{
}

CxxIncrementalGroup::~CxxIncrementalGroup() = default;

void CxxIncrementalGroup::SetDynamicInitializerOwners(
    cflat_cinterop::DynamicInitializerOwnerMap* owners,
    const cflat_cinterop::CxxImportOrder& importOrder)
{
    impl_->plan.dynamicInitializerOwners = owners;
    impl_->plan.cxxImportGroupOrder = importOrder;
}

std::unique_ptr<CxxIncrementalGroup> CxxIncrementalGroup::Create(
        const std::vector<std::string>& args, const std::string& headerSource,
        bool verbose, std::string& error, bool tolerateDiagnostics,
        const cflat_cinterop::ExtractRequest* macroReq,
        cflat_cinterop::ExtractResult* macroOut,
        const std::vector<std::string>& noDeferBodyKeys, bool forceEagerBodies)
{
    std::optional<llvm::TimeTraceScope> setupScope;
    setupScope.emplace("CxxGroupSetup");
    std::vector<std::string> storage = InterpreterArgs(args);
    DropDriverUnknownArgs(storage);
    std::vector<const char*> cargs;
    cargs.reserve(storage.size());
    for (const std::string& arg : storage) cargs.push_back(arg.c_str());

    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargets();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmPrinters();
    llvm::InitializeAllAsmParsers();

    clang::IncrementalCompilerBuilder builder;
    builder.SetCompilerArgs(cargs);
    auto compiler = builder.CreateCpp();
    if (!compiler)
    {
        error = ErrorText(compiler.takeError());
        return nullptr;
    }
    // Same reason as the extractor invocation: a forwarding destructor must stay a symbol
    // of its own (see CXXCtorDtorAliases in CClangExtract.cpp).
    (*compiler)->getCodeGenOpts().CXXCtorDtorAliases = false;
    /*
     * Parse only: the Interpreter would code-generate (and run its backend pipeline over) every
     * chunk, and cflat never uses those modules. Companion code comes from the group's one
     * demand pass (EmitCxxDemandCompanion) instead.
     */
    (*compiler)->getFrontendOpts().ProgramAction = clang::frontend::ParseSyntaxOnly;
    auto executorBuilder = std::make_unique<clang::IncrementalExecutorBuilder>();
    executorBuilder->IE = std::make_unique<ParseOnlyExecutor>();
    auto interpreter = clang::Interpreter::create(std::move(*compiler), std::move(executorBuilder));
    if (!interpreter)
    {
        error = ErrorText(interpreter.takeError());
        return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->interpreter = std::move(*interpreter);
    impl->verbose = verbose;
    if (auto* multiplex = dynamic_cast<clang::MultiplexConsumer*>(
            &impl->interpreter->getCompilerInstance()->getASTConsumer()))
    {
        auto recorder = std::make_unique<ChunkConsumer>();
        recorder->context = &impl->interpreter->getCompilerInstance()->getASTContext();
        recorder->poisoned = &impl->poisoned;
        recorder->causes = &impl->causes;
        recorder->plan = &impl->plan;
        recorder->lazyBodies = &impl->lazy;
        impl->announcer = recorder.get();
        auto& consumers = MultiplexAccess::ListOf(*multiplex);
        auto guarded = std::make_unique<StaticMemberGuard>(std::move(consumers),
            impl->interpreter->getCompilerInstance()->getDiagnostics(),
            impl->failedStaticInitializers);
        consumers.clear();
        consumers.push_back(std::move(recorder));
        consumers.push_back(std::move(guarded));
    }
    setupScope.reset();
    llvm::TimeTraceScope finalizeScope("CxxGroupHeaderFinalize");
    {
        DiagnosticScope diagnostics(impl->interpreter->getCompilerInstance()->getDiagnostics());
        impl->interpreter->getCompilerInstance()->getPreprocessor().addPPCallbacks(
            std::make_unique<IncludeCollector>(
                impl->interpreter->getCompilerInstance()->getPreprocessor(),
                impl->includedFiles, impl->includedFileIds, impl->includeGraph,
                impl->interpreter->getCompilerInstance()->getLangOpts(), impl->macroLayer));
        impl->macroLayer.pp = &impl->interpreter->getCompilerInstance()->getPreprocessor();
        impl->macroLayer.graph = &impl->includeGraph;
        /*
         * Skip the bodies of inline non-template functions, keeping their tokens: the demand
         * pass parses only the ones the program reaches (LazyBodies). Request chunks parse all.
         */
        clang::CompilerInstance& ci = *impl->interpreter->getCompilerInstance();
        clang::Preprocessor& pp = ci.getPreprocessor();
        clang::LangOptions& langOpts = ci.getLangOpts();
        const bool incrementalExtensions = langOpts.IncrementalExtensions;
        LazyBodies& lazy = impl->lazy;
        lazy.noDeferBodyKeys.insert(noDeferBodyKeys.begin(), noDeferBodyKeys.end());
        const bool trackHeaderScope = macroReq != nullptr && macroOut != nullptr
            && macroReq->cxxMode;
        std::function<void()> stopMacroCollector;
        if (macroReq != nullptr && macroOut != nullptr)
            stopMacroCollector = cflat_cinterop::AttachCxxMacroPrepass(pp, *macroReq, *macroOut);
        lazy.parser = static_cast<clang::Parser*>(pp.getCodeCompletionHandler());
        lazy.sema = &ci.getSema();
        lazy.poisoned = &impl->poisoned;
        lazy.causes = &impl->causes;
        lazy.vtableCauses = &impl->causes;
        // CFLAT_CXX_EAGER_BODIES=1 parses every body up front (A/B and bisecting a late body).
        if (lazy.parser != nullptr && !cflat_cinterop::CxxEagerBodies() && !forceEagerBodies)
        {
            lazy.parser->*AccessPrivate(ParserSkipBodiesTag{}) = true;
            lazy.active = true;
        }
        int headerBraceDepth = 0;
        // Set by a parse error so clang recovery consumes the rest of the malformed input.
        bool forceEof = false;
        const bool watchTokens = lazy.active || trackHeaderScope;
        IncrementalParseStateRestore parseState(pp, langOpts, diagnostics.consumer);
        // Use standard parsing for namespace statements so they cannot leave Sema in a bad scope.
        if (watchTokens || incrementalExtensions)
            pp.setTokenWatcher([&lazy, &pp, &headerBraceDepth, &forceEof, macroOut,
                                trackHeaderScope, &langOpts, incrementalExtensions,
                                namespaceBraceDepths = std::vector<int>{}, pendingNamespace = false,
                                previousKind = clang::tok::unknown,
                                expressionStatementDepth = -1, restoreAfterStatement = false,
                                injectedHeaderClosers = false, lastInHeader = false,
                                tokenFid = clang::FileID{}, tokenFidInHeader = false,
                                openDelimiters = std::vector<clang::tok::TokenKind>{}]
                               (const clang::Token& token) mutable {
                if (lazy.active) lazy.Observe(token);
                // Header text is parsed as clang++ parses it: no top-level statements. Chunk text
                // keeps the predictor below. The guard reapplies "off" after the predictor runs.
                // One header lookup per run of tokens from one file: the include-site lookup
                // would otherwise evict clang's FileID cache on every token.
                clang::SourceManager& tokenSources = pp.getSourceManager();
                const clang::SourceLocation tokenLoc = token.getLocation();
                const clang::FileID fid = tokenLoc.isValid()
                    ? tokenSources.getFileID(tokenSources.getExpansionLoc(tokenLoc)) : clang::FileID{};
                if (fid != tokenFid)
                {
                    tokenFid = fid;
                    tokenFidInHeader = LocInHeaderFile(tokenSources, tokenLoc);
                }
                const bool inHeader = tokenFidInHeader;
                if (lastInHeader && !inHeader) langOpts.IncrementalExtensions = incrementalExtensions;
                lastInHeader = inHeader;
                struct HeaderTokenGuard
                {
                    clang::LangOptions& options;
                    bool inHeader;
                    bool& forceEof;
                    ~HeaderTokenGuard()
                    {
                        if (inHeader || forceEof) options.IncrementalExtensions = false;
                    }
                } headerTokenGuard{langOpts, inHeader, forceEof};
                if (restoreAfterStatement)
                {
                    langOpts.IncrementalExtensions = incrementalExtensions;
                    expressionStatementDepth = -1;
                    restoreAfterStatement = false;
                }
                if (token.is(clang::tok::kw_namespace)) pendingNamespace = true;
                if (token.isOneOf(clang::tok::l_paren, clang::tok::l_brace, clang::tok::l_square))
                    openDelimiters.push_back(token.is(clang::tok::l_paren) ? clang::tok::r_paren
                        : token.is(clang::tok::l_brace) ? clang::tok::r_brace : clang::tok::r_square);
                else if (token.isOneOf(clang::tok::r_paren, clang::tok::r_brace, clang::tok::r_square))
                {
                    // A mismatched closer drops the openers it skips, as clang's recovery does.
                    auto match = std::find(openDelimiters.rbegin(), openDelimiters.rend(),
                                           token.getKind());
                    if (match != openDelimiters.rend())
                        openDelimiters.erase(std::prev(match.base()), openDelimiters.end());
                }
                if (token.is(clang::tok::l_brace))
                {
                    ++headerBraceDepth;
                    if (pendingNamespace)
                        namespaceBraceDepths.push_back(headerBraceDepth);
                    if (pendingNamespace) pendingNamespace = false;
                }
                else if (token.is(clang::tok::r_brace))
                {
                    if (expressionStatementDepth == headerBraceDepth)
                    {
                        langOpts.IncrementalExtensions = incrementalExtensions;
                        expressionStatementDepth = -1;
                    }
                    if (!namespaceBraceDepths.empty()
                        && namespaceBraceDepths.back() == headerBraceDepth)
                        namespaceBraceDepths.pop_back();
                    --headerBraceDepth;
                    if (expressionStatementDepth >= 0
                        && headerBraceDepth <= expressionStatementDepth)
                    {
                        langOpts.IncrementalExtensions = incrementalExtensions;
                        expressionStatementDepth = -1;
                    }
                }
                else if (pendingNamespace
                         && (token.is(clang::tok::semi) || token.is(clang::tok::equal)))
                    pendingNamespace = false;
                if (!namespaceBraceDepths.empty()
                    && namespaceBraceDepths.back() == headerBraceDepth
                    && expressionStatementDepth < 0
                    && (previousKind == clang::tok::l_brace
                        || previousKind == clang::tok::semi
                        || previousKind == clang::tok::r_brace)
                    && !pp.getSourceManager().isInSystemHeader(token.getLocation()))
                {
                    // System headers are well-formed C++; never toggle the extension inside them.
                    bool expressionStart = token.is(clang::tok::numeric_constant)
                        || token.is(clang::tok::string_literal)
                        || token.is(clang::tok::char_constant)
                        || token.is(clang::tok::coloncolon)
                        || token.is(clang::tok::star)
                        || token.is(clang::tok::amp)
                        || token.is(clang::tok::l_square)
                        || token.is(clang::tok::plusplus)
                        || token.is(clang::tok::minusminus)
                        || token.is(clang::tok::l_paren)
                        || token.is(clang::tok::exclaim)
                        || token.is(clang::tok::tilde)
                        || token.is(clang::tok::kw_true)
                        || token.is(clang::tok::kw_false)
                        || token.is(clang::tok::kw_nullptr)
                        || token.is(clang::tok::kw_sizeof)
                        || token.is(clang::tok::kw_static_cast)
                        || token.is(clang::tok::kw_dynamic_cast)
                        || token.is(clang::tok::kw_reinterpret_cast)
                        || token.is(clang::tok::kw_const_cast)
                        || token.is(clang::tok::kw_typeid)
                        || token.is(clang::tok::kw_alignof)
                        || token.is(clang::tok::kw_noexcept)
                        || token.is(clang::tok::kw_new)
                        || token.is(clang::tok::kw_delete)
                        || token.is(clang::tok::kw_throw)
                        || token.is(clang::tok::kw_return)
                        || token.is(clang::tok::kw_if)
                        || token.is(clang::tok::kw_switch)
                        || token.is(clang::tok::kw_for)
                        || token.is(clang::tok::kw_while)
                        || token.is(clang::tok::kw_do)
                        || token.is(clang::tok::kw_try)
                        || token.is(clang::tok::kw_goto);
                    // Macro expansions can start an expression without exposing its spelling at
                    // this location; use standard parsing for that namespace-scope construct.
                    if (token.getLocation().isMacroID()) expressionStart = true;
                    if (token.is(clang::tok::identifier) && token.getLocation().isFileID())
                    {
                        clang::SourceManager& sourceManager = pp.getSourceManager();
                        const auto fileId = sourceManager.getFileID(token.getLocation());
                        const auto buffer = sourceManager.getBufferData(fileId);
                        const unsigned offset = sourceManager.getFileOffset(token.getLocation())
                            + token.getLength();
                        llvm::StringRef rest = buffer.drop_front(offset);
                        while (!rest.empty()
                               && (rest.front() == ' ' || rest.front() == '\t'
                                   || rest.front() == '\r' || rest.front() == '\n'))
                            rest = rest.drop_front();
                        expressionStart = rest.empty() || rest.front() == ':'
                            || (rest.front() == '(' || rest.front() == '[' || rest.front() == '.'
                                || rest.front() == '?' || rest.front() == '=' || rest.front() == '+'
                                || rest.front() == '-'
                                || rest.front() == '*' || rest.front() == '/' || rest.front() == '%'
                                || rest.front() == '&' || rest.front() == '|'
                                || rest.front() == '^' || rest.front() == '!' || rest.front() == ','
                                || rest.front() == '}');
                    }
                    if (expressionStart)
                    {
                        langOpts.IncrementalExtensions = false;
                        expressionStatementDepth = headerBraceDepth;
                    }
                }
                if (expressionStatementDepth == headerBraceDepth
                    && token.is(clang::tok::semi))
                    restoreAfterStatement = true;
                previousKind = token.getKind();
                if (!trackHeaderScope) return;
                if (!injectedHeaderClosers && token.is(clang::tok::identifier)
                         && token.getIdentifierInfo() != nullptr
                         && token.getIdentifierInfo()->getName()
                            == "__cflat_header_scope_sentinel")
                {
                    // Clang's namespace nesting also counts: a malformed header can consume its own
                    // closing brace, so the brace count reads 0 while the namespace stays open.
                    unsigned semaScopes = 0;
                    if (lazy.sema != nullptr && lazy.sema->CurContext != nullptr)
                        for (clang::DeclContext* dc = lazy.sema->CurContext;
                             dc != nullptr && !dc->isTranslationUnit(); dc = dc->getParent())
                            ++semaScopes;
                    if (headerBraceDepth == 0 && semaScopes == 0) return;
                    injectedHeaderClosers = true;
                    macroOut->headerScopeOpen = true;
                    // A stray extra `}` (depth < 0) needs no closers: clang recovers from it.
                    if (headerBraceDepth < 0) return;
                    // Closers in reverse nesting order; a `;` ends the declaration a `}` cuts off.
                    std::vector<clang::tok::TokenKind> kinds;
                    for (auto it = openDelimiters.rbegin(); it != openDelimiters.rend(); ++it)
                    {
                        if (*it == clang::tok::r_brace
                            && (kinds.empty() || kinds.back() != clang::tok::r_brace))
                            kinds.push_back(clang::tok::semi);
                        kinds.push_back(*it);
                    }
                    if (std::find(kinds.begin(), kinds.end(), clang::tok::r_brace) == kinds.end())
                    {
                        kinds.push_back(clang::tok::semi);
                        kinds.insert(kinds.end(), semaScopes, clang::tok::r_brace);
                    }
                    const unsigned total = static_cast<unsigned>(kinds.size());
                    auto closers = std::make_unique<clang::Token[]>(total);
                    for (unsigned i = 0; i < total; ++i)
                    {
                        closers[i].startToken();
                        closers[i].setKind(kinds[i]);
                        closers[i].setLength(1);
                        closers[i].setLocation(token.getLocation());
                    }
                    pp.EnterTokenStream(std::move(closers), total,
                                       /*DisableMacroExpansion*/ true,
                                       /*IsReinject*/ false);
                }
            });
        auto ptu = [&] {
            llvm::TimeTraceScope parseScope("CxxGroupHeaderParse");
            // A parse error fails the whole header parse and discards this interpreter, so the
            // non-incremental fallback never reaches a request parse; restored after Parse anyway.
            // An open namespace stops only at `}` or eof, never at the incremental input-end
            // token, so a malformed header always ends at eof (the extension is off there).
            diagnostics.consumer.onParseError = [&] {
                forceEof = true;
                langOpts.IncrementalExtensions = false;
            };
            auto parsed = impl->interpreter->Parse(headerSource);
            return parsed;
        }();
        parseState.Restore();
        if (stopMacroCollector) stopMacroCollector();
        if (lazy.active)
        {
            lazy.active = false;
            lazy.parser->*AccessPrivate(ParserSkipBodiesTag{}) = false;
            lazy.recent.clear();
            // An unterminated capture cannot be replayed; that function stays declared only.
            if (lazy.capturing != nullptr)
                for (auto it = lazy.bodies.begin(); it != lazy.bodies.end(); ++it)
                    if (&it->second == lazy.capturing)
                    {
                        lazy.bodies.erase(it);
                        break;
                    }
            lazy.capturing = nullptr;
            lazy.MarkPending(/*forCodeGen*/ false);
            if (verbose)
                std::cout << std::format("[verbose] C++ header parse: {} inline bod(ies) "
                                         "deferred\n", lazy.bodies.size());
        }
        impl->headerHadDiagnostics = diagnostics.consumer.errors != 0;
        if (!ptu)
        {
            error = ErrorText(ptu.takeError());
            if (error.empty()) error = diagnostics.consumer.firstError;
            return nullptr;
        }
        // Raised after clang's error check (ResolveUsedVTableDeletes runs in HandleTranslationUnit),
        // so a tolerated header would otherwise keep a virtual destructor with an unusable delete.
        if (!impl->lazy.vtableDeleteDiagnostic.empty())
        {
            error = "clang: " + impl->lazy.vtableDeleteDiagnostic;
            return nullptr;
        }
        if (!tolerateDiagnostics && diagnostics.consumer.errors != 0)
        {
            error = diagnostics.consumer.firstError;
            return nullptr;
        }
        impl->headerRoot = (*ptu).TUPart;
        impl->headerModule = (*ptu).TheModule.get();
    }
    /*
     * Tracked from here on: what a request chunk leaves in the TU (TuStateEvents). With a
     * listener already in place the state is untracked and every request counts as leaving some.
     */
    {
        clang::CompilerInstance& ci = *impl->interpreter->getCompilerInstance();
        if (ci.getASTContext().getASTMutationListener() == nullptr)
        {
            impl->stateEvents.context = &ci.getASTContext();
            impl->stateListener = std::make_unique<TuStateListener>(impl->stateEvents);
            ci.getASTContext().setASTMutationListener(impl->stateListener.get());
            ci.getSema().TemplateInstCallbacks.push_back(
                std::make_unique<TuStateInstantiations>(impl->stateEvents));
            ci.getPreprocessor().addPPCallbacks(
                std::make_unique<TuStateDirectives>(impl->stateEvents, ci.getSourceManager()));
            impl->stateTracked = true;
        }
    }
    return std::unique_ptr<CxxIncrementalGroup>(
        new CxxIncrementalGroup(std::move(impl)));
}

void CxxIncrementalGroup::SetOwnIncludeRoots(const std::vector<std::string>& roots)
{
    impl_->macroLayer.ownRoots = roots;
    impl_->macroLayer.rootsKnown = true;
    impl_->macroLayer.reachVersion = 0;
    impl_->macroLayer.Hide();
}

void CxxIncrementalGroup::SetImportLineIncludes(std::function<std::vector<std::string>()> lines)
{
    impl_->importLineIncludes = std::move(lines);
}

bool CxxIncrementalGroup::HarvestHeader(const cflat_cinterop::ExtractRequest& req,
                                         cflat_cinterop::ExtractResult& out,
                                         std::string& error)
{
    if (impl_ == nullptr || impl_->headerRoot == nullptr)
    {
        error = "incremental header parse returned no translation-unit part";
        return false;
    }
    DiagnosticScope diagnostics(impl_->interpreter->getCompilerInstance()->getDiagnostics());
    diagnostics.consumer.causes = &impl_->causes;
    diagnostics.consumer.sema = &impl_->interpreter->getCompilerInstance()->getSema();
    diagnostics.consumer.declKeys = &impl_->lazy.declKeys;
    diagnostics.consumer.failureScope = &impl_->failureScope;
    cflat_cinterop::ExtractRequest effective = req;
    if (effective.RecordsDefinitionDemand()) effective.demandPlan = &impl_->plan;
    effective.operatorIndex = &impl_->operatorIndex;
    effective.specialMemberRecords = &impl_->specialMemberRecords;
    effective.scopeIncludeEdges = &impl_->includeGraph.scopeEdges;
    const bool harvested = cflat_cinterop::ExtractCxxIncremental(
        effective, *impl_->interpreter->getCompilerInstance(), impl_->headerRoot,
        impl_->headerRoot, {}, impl_->headerModule, out, error, true);
    if (harvested && effective.demandPlan != nullptr)
    {
        out.demandRecorded = true;
        out.cxxDynamicInitializerSymbols = impl_->plan.dynamicInitializerCandidates;
    }
    if (harvested && out.demandRecorded) impl_->demandHeaderHarvested = true;
    out.includedFiles = impl_->includedFiles;
    return harvested;
}

bool CxxIncrementalGroup::LookupMacro(const std::string& name, MacroLookup& out) const
{
    if (impl_ == nullptr || name.empty()) return false;
    clang::Preprocessor& pp = impl_->interpreter->getCompilerInstance()->getPreprocessor();
    auto found = pp.getIdentifierTable().find(name);
    if (found == pp.getIdentifierTable().end()) return false;
    const clang::IdentifierInfo* ii = found->getValue();
    if (ii == nullptr || !ii->hasMacroDefinition()) return false;
    const clang::MacroInfo* mi = pp.getMacroInfo(ii);
    if (mi == nullptr || mi->isBuiltinMacro()) return false;
    const clang::SourceManager& sm = pp.getSourceManager();
    const clang::SourceLocation loc = mi->getDefinitionLoc();
    out = MacroLookup{};
    out.functionLike = mi->isFunctionLike();
    out.variadic = mi->isVariadic();
    out.systemHeader = loc.isValid() && sm.isInSystemHeader(loc);
    const clang::PresumedLoc pl = sm.getPresumedLoc(loc);
    if (pl.isValid())
    {
        out.file = pl.getFilename() != nullptr ? pl.getFilename() : "";
        out.line = (int)pl.getLine();
        out.col = (int)pl.getColumn();
    }
    for (const clang::IdentifierInfo* p : mi->params())
        out.params.push_back(p->getName().str());
    for (const clang::Token& tok : mi->tokens())
    {
        if (!out.body.empty()) out.body += ' ';
        out.body += pp.getSpelling(tok);
    }
    return true;
}

std::vector<std::string_view> CxxIncrementalGroup::IncludedFileBuffers() const
{
    std::vector<std::string_view> buffers;
    if (impl_ == nullptr) return buffers;
    const clang::SourceManager& sm = impl_->interpreter->getCompilerInstance()->getSourceManager();
    buffers.reserve(impl_->includedFileIds.size());
    for (clang::FileID id : impl_->includedFileIds)
    {
        std::optional<llvm::StringRef> data = sm.getBufferDataOrNone(id);
        buffers.push_back(data ? std::string_view(data->data(), data->size()) : std::string_view());
    }
    return buffers;
}

bool CxxIncrementalGroup::PrecheckSpelling(const std::string& spelling, std::string& error)
{
    static unsigned nextId = 0;
    const std::string typedefName = "__cflat_precheck_" + std::to_string(nextId++);
    DiagnosticScope diagnostics(impl_->interpreter->getCompilerInstance()->getDiagnostics());
    auto ptu = impl_->interpreter->Parse(
        "typedef " + spelling + " " + typedefName + ";\n");
    impl_->macroLayer.Hide();
    if (!ptu)
    {
        // Consume the Expected either way; an unchecked one aborts under LLVM assertions.
        const std::string parseError = ErrorText(ptu.takeError());
        error = diagnostics.consumer.firstError;
        if (error.empty()) error = parseError;
        return false;
    }

    clang::TypedefNameDecl* typedefDecl = nullptr;
    for (clang::Decl* decl : (*ptu).TUPart->decls())
    {
        auto* candidate = llvm::dyn_cast<clang::TypedefNameDecl>(decl);
        if (candidate != nullptr && candidate->getNameAsString() == typedefName)
        {
            typedefDecl = candidate;
            break;
        }
    }
    if (typedefDecl == nullptr)
    {
        error = std::format("C++ type '{}' could not be prechecked", spelling);
        return false;
    }

    return diagnostics.consumer.errors == 0;
}

bool CxxIncrementalGroup::HasPrefixSource(const std::string& source) const
{
    return !source.empty() && impl_->prefixSources.count(source) != 0;
}

bool CxxIncrementalGroup::HasDemandChunkSource(const std::string& source) const
{
    return std::find(impl_->demandChunkSources.begin(), impl_->demandChunkSources.end(), source)
        != impl_->demandChunkSources.end();
}

void CxxIncrementalGroup::NoteReplayedDemandOrder(uint64_t order)
{
    impl_->demandChunkHighestOrder = std::max(impl_->demandChunkHighestOrder, order);
}

bool CxxIncrementalGroup::HasDemandHeaderHarvest() const
{
    return impl_->demandHeaderHarvested;
}

std::string CxxIncrementalGroup::UnseenPrefixSource(const std::string& source) const
{
    std::string result = source;
    std::vector<std::string> known(impl_->prefixSources.begin(), impl_->prefixSources.end());
    std::sort(known.begin(), known.end(), [](const auto& a, const auto& b) {
        return a.size() > b.size();
    });
    for (const std::string& prefix : known)
    {
        size_t pos = 0;
        while (!prefix.empty() && (pos = result.find(prefix, pos)) != std::string::npos)
            result.erase(pos, prefix.size());
    }
    return result;
}

void CxxIncrementalGroup::RememberPrefixSource(const std::string& source)
{
    if (!source.empty()) impl_->prefixSources.insert(source);
}

bool CxxIncrementalGroup::ParseRequest(const cflat_cinterop::ExtractRequest& req,
                                       const std::string& source,
                                       cflat_cinterop::ExtractResult& out,
                                       std::string& error)
{
    // Decided on every return: did this request leave TU state (TuStateEvents, a kept PTU)?
    struct LeftStateScope
    {
        Impl& impl;
        const uint64_t before;
        ~LeftStateScope()
        {
            impl.lastRequestLeftState = !impl.stateTracked || impl.stateEvents.count != before
                || impl.interpreter->getCompilerInstance()->getASTContext().getASTMutationListener()
                       != impl.stateListener.get();
        }
    } leftState{ *impl_, impl_->stateEvents.count };
    impl_->lastDiagnostics.clear();
    impl_->lastDiagnosticGroups.clear();
    impl_->lastErrorInputLocations.clear();
    impl_->lastInputBufferLineCounts.clear();
    impl_->lastErrorsAllInInput = true;
    impl_->refusedConstructors.clear();
    auto recordErrorLocations = [&](const CountingDiagnosticConsumer& consumer,
                                    std::string_view parsedText) {
        if (consumer.errors == 0) return;
        if (!consumer.allErrorsInInput) impl_->lastErrorsAllInInput = false;
        impl_->lastErrorInputLocations.insert(consumer.errorInputLocations.begin(),
                                              consumer.errorInputLocations.end());
        const unsigned lineCount = 1 + std::count(parsedText.begin(), parsedText.end(), '\n');
        for (const auto& location : consumer.errorInputLocations)
            impl_->lastInputBufferLineCounts[location.first] = lineCount;
    };
    // Bodies already poisoned before this parse; the replay entry records only this parse's own.
    std::unordered_set<const clang::FunctionDecl*> poisonedBefore;
    for (const auto& [function, verdict] : impl_->poisoned) poisonedBefore.insert(function);
    std::string typeKey;
    for (const auto& request : req.cxxTypeRequests)
        typeKey += request.cflatName + "\n";
    const std::string wrapperName = req.cxxFunctionWrapperNames.size() == 1
        ? req.cxxFunctionWrapperNames.front() : std::string{};
    const bool wrapperBatch = req.cxxWrapperBatch || !wrapperName.empty();
    if (!wrapperName.empty())
    {
        auto found = impl_->wrapperResults.find(wrapperName);
        if (found != impl_->wrapperResults.end())
        {
            out = found->second;
            return true;
        }
    }
    // Type requests recover per declaration like a request TU; a wrapper request is all or nothing.
    // Macro probes are one independent line each: a body that is no expression drops only itself.
    const bool recoverDeclarations = (!typeKey.empty() && !wrapperBatch) || !req.cxxMacroProbes.empty();
    std::string chunk = source;
    // A request for a type named through the call returning it: its markers and member uses
    // print private nested names; alias each one (see AliasCxxNestedSpecializationNames).
    if (std::any_of(req.cxxTypeRequests.begin(), req.cxxTypeRequests.end(),
                    [](const auto& request) {
                        return cflat_cinterop::IsCxxAccessFreeSpelling(request.cxxSpelling);
                    }))
        chunk = cflat_cinterop::AliasCxxNestedSpecializationNames(chunk);
    /*
     * An earlier batch chunk may already define this wrapper (a default-argument wrapper whose
     * member was refused at the time, or a std::function bridge ctor). Parse under a fresh name,
     * then restore the requested name in the result; both definitions are weak and identical.
     */
    // Wrapper names re-spelled in this chunk, fresh name -> requested name.
    std::vector<std::pair<std::string, std::string>> renamedWrappers;
    auto identChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    // Rewrites NAME and its NAME_cpp helper, never a longer identifier that starts with NAME.
    auto rewrite = [&](const std::string& name, const std::string& fresh) {
        bool changed = false;
        for (size_t pos = 0; (pos = chunk.find(name, pos)) != std::string::npos;)
        {
            size_t after = pos + name.size();
            if (chunk.compare(after, 4, "_cpp") == 0) after += 4;
            if ((pos != 0 && identChar(chunk[pos - 1]))
                || (after < chunk.size() && identChar(chunk[after])))
            {
                pos += name.size();
                continue;
            }
            chunk.replace(pos, name.size(), fresh);
            pos += fresh.size();
            changed = true;
        }
        return changed;
    };
    /*
     * A failed attempt's definitions stay emitted in the Interpreter's CodeGen module, so every
     * retry re-spells all earlier renames too, not just the new one.
     */
    auto renameWrapper = [&](const std::string& name) {
        auto freshName = [&](const std::string& original) {
            return std::format("{}__cflat_again{}", original, impl_->wrapperRenames++);
        };
        const std::string fresh = freshName(name);
        if (!rewrite(name, fresh)) return false;
        for (auto& [renamed, original] : renamedWrappers)
        {
            const std::string next = freshName(original);
            rewrite(renamed, next);
            renamed = next;
        }
        renamedWrappers.emplace_back(fresh, name);
        return true;
    };
    clang::ASTContext& context = impl_->interpreter->getCompilerInstance()->getASTContext();
    std::set<std::string> chunkWrappers;
    // A std::function bridge ctor is the same kind of weak helper: a second request for the
    // spelling (its first came from a cache hit that a demand replay re-parsed) re-defines it.
    for (const char* helperPrefix : { "__cflat_dflt_", "__cflat_std_function_ctor_" })
        for (size_t pos = 0; (pos = chunk.find(helperPrefix, pos)) != std::string::npos;)
        {
            size_t end = pos;
            while (end < chunk.size() && identChar(chunk[end])) ++end;
            std::string name = chunk.substr(pos, end - pos);
            if (name.ends_with("_cpp")) name.resize(name.size() - 4);
            chunkWrappers.insert(std::move(name));
            pos = end;
        }
    for (const std::string& name : chunkWrappers)
        if (!context.getTranslationUnitDecl()->lookup(
                clang::DeclarationName(&context.Idents.get(name))).empty())
            renameWrapper(name);
    const std::vector<clang::TranslationUnitDecl*>* preludeRoots = nullptr;
    {
        /*
         * Commit the leading #include lines first, in their own chunk. A failed chunk that is the
         * first to include a header rolls back the header's decls, but its include guard stays
         * set, so every later chunk would see the header as empty ("undeclared identifier 'std'").
         */
        size_t bodyStart = 0;
        // Only includes: any other directive (a request's `#pragma clang diagnostic`) belongs
        // to its own chunk, never to the TU every later request parses in.
        while (bodyStart < chunk.size()
               && (chunk.compare(bodyStart, 8, "#include") == 0 || chunk[bodyStart] == '\n'))
        {
            const size_t end = chunk.find('\n', bodyStart);
            bodyStart = end == std::string::npos ? chunk.size() : end + 1;
        }
        const std::string prelude = chunk.substr(0, bodyStart);
        if (!prelude.empty() && bodyStart < chunk.size())
        {
            auto known = impl_->preludeRoots.find(prelude);
            if (known == impl_->preludeRoots.end())
            {
                const std::string unseen = UnseenIncludeLines(
                    impl_->interpreter->getCompilerInstance()->getPreprocessor(), prelude);
                std::vector<clang::TranslationUnitDecl*> roots;
                if (!unseen.empty())
                {
                    /*
                     * One Parse per import line, in prelude order: an unseen header sees the macros
                     * of its own line's earlier headers (a grouped import's header may rely on one),
                     * never another dependency line's - clang++ on that line alone would not.
                     */
                    clang::Preprocessor& pp = impl_->interpreter->getCompilerInstance()->getPreprocessor();
                    const auto linesOf = [](std::string_view text) {
                        std::vector<std::string_view> lines;
                        for (size_t at = 0; at < text.size();)
                        {
                            size_t end = text.find('\n', at);
                            if (end == std::string_view::npos) end = text.size();
                            if (end > at) lines.push_back(text.substr(at, end - at));
                            at = end + 1;
                        }
                        return lines;
                    };
                    const auto contains = [](const std::vector<std::string_view>& lines, std::string_view line) {
                        return std::find(lines.begin(), lines.end(), line) != lines.end();
                    };
                    const std::vector<std::string> importLines = impl_->importLineIncludes
                        ? impl_->importLineIncludes() : std::vector<std::string>{};
                    std::vector<std::vector<std::string_view>> importLineLines;
                    for (const std::string& importLine : importLines)
                        importLineLines.push_back(linesOf(importLine));
                    std::vector<std::pair<size_t, std::string>> slices;   // import line, its lines
                    for (std::string_view line : linesOf(unseen))
                    {
                        size_t owner = std::string::npos;
                        for (size_t i = 0; i < importLineLines.size() && owner == std::string::npos; ++i)
                            if (contains(importLineLines[i], line)) owner = i;
                        if (slices.empty() || slices.back().first != owner) slices.push_back({ owner, {} });
                        slices.back().second.append(line);
                        slices.back().second += '\n';
                    }
                    for (const auto& [owner, slice] : slices)
                    {
                        if (owner != std::string::npos)
                        {
                            const auto sliceLines = linesOf(slice);
                            for (std::string_view line : importLineLines[owner])
                                if (!contains(sliceLines, line))
                                    if (auto file = ResolveIncludeLine(pp, line); file && pp.alreadyIncluded(*file))
                                        impl_->macroLayer.ShowReached(&file->getFileEntry());
                        }
                        DiagnosticScope diagnostics(
                            impl_->interpreter->getCompilerInstance()->getDiagnostics());
                        auto ptu = impl_->interpreter->Parse(slice);
                        impl_->macroLayer.Hide();
                        recordErrorLocations(diagnostics.consumer, slice);
                        if (!ptu)
                        {
                            const std::string parseError = ErrorText(ptu.takeError());
                            error = diagnostics.consumer.firstError;
                            if (error.empty()) error = parseError;
                            return false;
                        }
                        ++impl_->stateEvents.count;   // a kept PTU
                        roots.push_back((*ptu).TUPart);
                    }
                }
                known = impl_->preludeRoots.emplace(prelude, std::move(roots)).first;
            }
            preludeRoots = &known->second;
            chunk.erase(0, bodyStart);
        }
    }
    clang::PartialTranslationUnit* parsed = nullptr;
    std::vector<clang::Decl*> announced;
    unsigned parsedAttempt = 0;
    // A drop over a not-yet-defined CFlat record: the request reports that error as firstError.
    // Any other drop is an ordinary recovery.
    std::string recoveredError;
    std::string recoveredFirstError;
    for (unsigned attempt = 0;; ++attempt)
    {
        DiagnosticScope diagnostics(impl_->interpreter->getCompilerInstance()->getDiagnostics());
        diagnostics.consumer.causes = &impl_->causes;
        diagnostics.consumer.sema = &impl_->interpreter->getCompilerInstance()->getSema();
        diagnostics.consumer.declKeys = &impl_->lazy.declKeys;
        diagnostics.consumer.failureScope = &impl_->failureScope;
        out.firstErrorNoViableAtRequest = false;
        // A retry chunk has its explicit instantiations removed (PrepareRetryChunk).
        const bool explicitInstantiation = chunk.starts_with("template class ")
            || chunk.find("\ntemplate class ") != std::string::npos;
        announced.clear();
        clang::ASTContext& astContext = impl_->interpreter->getCompilerInstance()->getASTContext();
        std::vector<clang::NamespaceDecl*> namespaces;
        if (chunk.find("namespace ") != std::string::npos)
            namespaces = VisibleTopLevelNamespaces(astContext);
        if (impl_->announcer != nullptr) impl_->announcer->sink = &announced;
        auto ptu = impl_->interpreter->Parse(chunk);
        impl_->macroLayer.Hide();
        recordErrorLocations(diagnostics.consumer, chunk);
        if (!ptu && !namespaces.empty()) RestoreTopLevelNamespaces(astContext, namespaces);
        // No longer invalid, so it must be poisoned for a body that already reaches it.
        for (clang::FunctionDecl* failed : diagnostics.consumer.failedFunctions)
        {
            if (RevalidateFailedConstructor(failed))
            {
                auto cause = impl_->causes.find(failed);
                impl_->poisoned.emplace(failed, cause != impl_->causes.end() ? cause->second
                    : diagnostics.consumer.firstError);
            }
            impl_->NoteRefusedConstructor(failed);
        }
        if (impl_->announcer != nullptr) impl_->announcer->sink = nullptr;
        // A revalidated constructor parses clean: a helper that selected it is refused here.
        if (ptu && wrapperBatch && !impl_->poisoned.empty())
            for (clang::Decl* decl : announced)
                if (const std::string cause = impl_->SelectedPoisonedConstructor(decl); !cause.empty())
                {
                    error = cause;
                    impl_->lastDiagnostics += (impl_->lastDiagnostics.empty() ? "" : "\n") + cause;
                    impl_->lastDiagnosticGroups.push_back({ cause, false });
                    return false;
                }
        if (impl_->verbose && impl_->announcer != nullptr)
            for (const std::string& name : impl_->announcer->neutralized)
                std::cout << "[verbose] incremental request helper " << name
                          << " uses a member that failed to instantiate earlier; emptied\n";
        if (impl_->announcer != nullptr) impl_->announcer->neutralized.clear();
        if (ptu)
        {
            // An error raised while instantiating at the end of the chunk does not fail Parse.
            // One over an incomplete CFlat record leaves nothing sound to harvest.
            if (explicitInstantiation && !diagnostics.consumer.incompleteRecordError.empty())
            {
                error = diagnostics.consumer.incompleteRecordError;
                impl_->lastDiagnostics += (impl_->lastDiagnostics.empty() ? "" : "\n")
                    + diagnostics.consumer.allText;
                diagnostics.consumer.FinalizeKeys();
                impl_->AppendDiagnosticGroups(diagnostics.consumer.errorGroups);
                return false;
            }
            ++impl_->stateEvents.count;   // a kept PTU
            parsed = &*ptu;
            parsedAttempt = attempt;
            break;
        }
        // Consume the Expected either way; an unchecked one aborts under LLVM assertions.
        const std::string parseError = ErrorText(ptu.takeError());
        error = diagnostics.consumer.firstError;
        out.firstErrorNoViableAtRequest = diagnostics.consumer.firstErrorNoViableAtInput;
        if (error.empty()) error = parseError;
        impl_->lastDiagnostics += (impl_->lastDiagnostics.empty() ? "" : "\n")
            + diagnostics.consumer.allText;
        diagnostics.consumer.FinalizeKeys();
        impl_->AppendDiagnosticGroups(diagnostics.consumer.errorGroups);
        /*
         * An earlier chunk already defines a generated wrapper this chunk repeats (a batch that
         * emitted it while its member was refused). Parse the repeat under a fresh name.
         */
        static const std::string kRedefinition = "redefinition of '__cflat_";
        if (!wrapperBatch && error.starts_with(kRedefinition)) return false;
        if (wrapperBatch && attempt < 16 && error.starts_with(kRedefinition))
        {
            const size_t start = kRedefinition.size() - std::string("__cflat_").size();
            const size_t end = error.find('\'', start);
            std::string name = error.substr(start, end - start);
            if (name.ends_with("_cpp")) name.resize(name.size() - 4);
            if (renameWrapper(name)) continue;
        }
        // The failed instantiations keep bodies with error nodes, CodeGen has no guard for
        // them, and it may already have them queued. Empty them, as the request-TU sweep does.
        auto emptyFailedFunctions = [&] {
            clang::ASTContext& context =
                impl_->interpreter->getCompilerInstance()->getASTContext();
            for (clang::FunctionDecl* function : diagnostics.consumer.failedFunctions)
                if (function->doesThisDeclarationHaveABody())
                {
                    function->setBody(clang::CompoundStmt::CreateEmpty(
                        context, /*NumStmts*/ 0, /*HasFPFeatures*/ false));
                    auto cause = impl_->causes.find(function);
                    impl_->poisoned.emplace(function, cause != impl_->causes.end()
                                                          ? cause->second : error);
                }
        };
        // The explicit instantiation left records invalid over an incomplete CFlat record; a
        // retry would harvest, and emit, bodies built on them. Refuse the request instead.
        if (explicitInstantiation && (!diagnostics.consumer.incompleteRecordError.empty()
                                      || diagnostics.consumer.incompleteRecordInvolved))
        {
            emptyFailedFunctions();
            if (!diagnostics.consumer.incompleteRecordError.empty())
                error = diagnostics.consumer.incompleteRecordError;
            return false;
        }
        std::string kept, dropped;
        if (!recoverDeclarations || attempt >= 3
            || !DropBlamedDeclarations(chunk, diagnostics.consumer.blamedLines,
                                       diagnostics.consumer.failedMembers, kept, dropped))
        {
            // A later chunk's use raises no error again; the demand check must still see it.
            for (clang::FunctionDecl* function : diagnostics.consumer.failedFunctions)
            {
                auto cause = impl_->causes.find(function);
                impl_->poisoned.emplace(function, cause != impl_->causes.end()
                                                      ? cause->second : error);
            }
            return false;
        }
        emptyFailedFunctions();
        if (recoveredError.empty()) recoveredError = diagnostics.consumer.incompleteRecordError;
        if (recoveredFirstError.empty()) recoveredFirstError = diagnostics.consumer.firstError;
        if (impl_->verbose && req.cxxMacroProbes.empty())
            std::cout << std::format("[verbose] incremental request dropped declarations after "
                                     "'{}':\n{}", error, dropped);
        else if (impl_->verbose)
            std::cout << std::format("[verbose] macro probe batch dropped {} probe(s) that are no "
                                     "expression\n", std::count(dropped.begin(), dropped.end(), '\n'));
        chunk = PrepareRetryChunk(kept, attempt + 1);
        // The failed attempt's default-argument wrappers stay emitted in CodeGen's module too;
        // a kept one re-defined under its old name fails CodeGen and crashes GenModule.
        for (const std::string& name : chunkWrappers)
            if (std::none_of(renamedWrappers.begin(), renamedWrappers.end(),
                             [&](const auto& entry) { return entry.second == name; }))
                renameWrapper(name);
        for (auto& [renamed, original] : renamedWrappers)
        {
            const std::string next =
                std::format("{}__cflat_again{}", original, impl_->wrapperRenames++);
            rewrite(renamed, next);
            renamed = next;
        }
    }
    error.clear();
    cflat_cinterop::ExtractRequest effective = req;
    effective.poisonedFunctions = &impl_->poisoned;
    effective.errorCauses = &impl_->causes;
    if (effective.emitDefinitions || wrapperBatch) effective.demandPlan = &impl_->plan;
    effective.operatorIndex = &impl_->operatorIndex;
    effective.specialMemberRecords = &impl_->specialMemberRecords;
    effective.vtableDeleteVerdict = [this](const clang::CXXRecordDecl* record) -> std::string {
        // Only a class-scope operator delete can make the deleting destructor unusable.
        if (record == nullptr || impl_->lazy.sema == nullptr
            || !impl_->lazy.HasClassSpecificDelete(record))
            return {};
        const clang::CXXRecordDecl* definition = record->getDefinition();
        if (definition == nullptr || definition->isDependentContext()) return {};
        // A template's virtual destructor body is instantiated only on use; instantiate it so
        // ResolveVTableDelete sees the body Sema would have checked for the vtable.
        if (const clang::CXXDestructorDecl* dtor = definition->getDestructor();
            dtor != nullptr && dtor->isVirtual() && !dtor->isDeleted() && !dtor->isDefined())
        {
            impl_->lazy.sema->MarkFunctionReferenced(
                dtor->getLocation(), const_cast<clang::CXXDestructorDecl*>(dtor),
                /*MightBeOdrUse*/ true);
            impl_->lazy.sema->PerformPendingInstantiations();
        }
        return impl_->lazy.ResolveVTableDelete(definition, /*classSpecificOnly*/ true,
                                               /*poison*/ false);
    };
    // A retry renamed the thunks with its tag; the extractor looks them up by that name.
    if (parsedAttempt > 0 && !effective.cxxThunkSuffix.empty())
        effective.cxxThunkSuffix = PrepareRetryChunk(effective.cxxThunkSuffix, parsedAttempt);
    for (auto& name : effective.cxxFunctionWrapperNames)
        for (const auto& [renamed, original] : renamedWrappers)
            if (name == original) name = renamed;
    if (wrapperBatch)
    {
        effective.requireInScope = false;
        effective.checkHeaderScope = false;
    }
    if (!wrapperName.empty())
    {
        effective.emitDefinitions = true;
        effective.assumeInlineDefinitions = false;
    }
    if (effective.requireInScope) effective.scopeIncludeEdges = &impl_->includeGraph.scopeEdges;
    std::vector<clang::TranslationUnitDecl*> extraRoots;
    if (req.emitDefinitions && !typeKey.empty())
    {
        auto found = impl_->typeRoots.find(typeKey);
        if (found != impl_->typeRoots.end()) extraRoots.push_back(found->second);
    }
    const bool harvested = cflat_cinterop::ExtractCxxIncremental(
        effective, *impl_->interpreter->getCompilerInstance(), parsed->TUPart,
        wrapperBatch ? nullptr : impl_->headerRoot, extraRoots,
        parsed->TheModule.get(), out, error, false, wrapperBatch ? nullptr : preludeRoots,
        &announced);
    if (harvested && effective.emitDefinitions && effective.demandPlan != nullptr)
        out.demandRecorded = true;
    if (harvested && out.demandRecorded)
    {
        auto& replay = out.demandReplayChunk;
        // Above every chunk replayed here, so a stored dependency never sorts after a new chunk.
        replay.order = std::max<uint64_t>(impl_->demandChunkSources.size(),
                                          impl_->demandChunkHighestOrder) + 1;
        replay.source = source;
        replay.prefixSource = req.demandPrefixSource;
        // Store the whole prefix, not this group's unseen part of it: a replay re-strips it
        // against its own group, which may not have parsed this compile's earlier chunks.
        const size_t prefixAt = req.demandPrefixOffset;
        if (!req.demandPrefixSource.empty() && prefixAt != std::string::npos
            && prefixAt <= source.size())
        {
            const std::string unseen = UnseenPrefixSource(req.demandPrefixSource);
            if (source.compare(prefixAt, unseen.size(), unseen) == 0)
            {
                replay.source = source.substr(0, prefixAt) + req.demandPrefixSource
                    + source.substr(prefixAt + unseen.size());
                replay.prefixOffset = prefixAt;
            }
        }
        replay.typeRequests = req.cxxTypeRequests;
        replay.noDeferBodyKeys.assign(impl_->lazy.noDeferBodyKeys.begin(),
                                      impl_->lazy.noDeferBodyKeys.end());
        std::sort(replay.noDeferBodyKeys.begin(), replay.noDeferBodyKeys.end());
        replay.markerPrefix = req.cxxRequestMarkerPrefix;
        replay.thunkSuffix = req.cxxThunkSuffix;
        replay.wrapperNames = req.cxxFunctionWrapperNames;
        replay.wrapperBatch = req.cxxWrapperBatch;
        replay.autoInstantiate = req.autoInstantiateCxxTypes;
        replay.completeSpecialMembers = req.completeCxxSpecialMembers;
        /*
         * Only bodies that failed in THIS chunk's parse: a verdict from an earlier chunk or a
         * demand check belongs to another request (possibly another program's [cpp] source).
         */
        for (const auto& [function, verdict] : impl_->poisoned)
            if (!poisonedBefore.contains(function))
            {
                replay.poisonedBodies.emplace_back(BodyVerdictKey(function), verdict);
                if (std::vector<std::string> keys = impl_->lazy.KeysOf(function); !keys.empty())
                    replay.poisonedBodyKeys[BodyVerdictKey(function)] = std::move(keys);
            }
        std::sort(replay.poisonedBodies.begin(), replay.poisonedBodies.end());
        impl_->demandChunkSources.push_back(replay.source);
        impl_->demandChunkHighestOrder = std::max(impl_->demandChunkHighestOrder, replay.order);
    }
    if (harvested && out.firstError.empty())
        out.firstError = !recoveredError.empty() ? recoveredError
            : out.records.empty() ? recoveredFirstError : std::string();
    if (harvested && !renamedWrappers.empty())
    {
        if (out.demandRecorded)
            for (const auto& [renamed, original] : renamedWrappers)
                impl_->plan.renamed[original] = renamed;
        llvm::Module* module = parsed->TheModule.get();
        for (const auto& [renamed, original] : renamedWrappers)
        {
            for (auto& sig : out.sigs)
            {
                if (sig.name == renamed) sig.name = original;
                if (sig.linkageName == renamed) sig.linkageName = original;
            }
            for (auto& name : out.droppedCxxDefaultWrappers)
                if (name == renamed) name = original;
            if (module != nullptr)
                if (llvm::GlobalValue* value = module->getNamedValue(renamed))
                    value->setName(original);
        }
        // The harvested bitcode also holds what the extractor emitted itself beyond the chunk's
        // PTU module, so rename inside it rather than re-serializing the PTU module.
        if (!out.bitcode.empty())
        {
            llvm::LLVMContext bitcodeContext;
            auto parsedBitcode = llvm::parseBitcodeFile(
                llvm::MemoryBufferRef(out.bitcode, "cflat-incremental-request"), bitcodeContext);
            if (!parsedBitcode)
            {
                error = "renaming default-argument wrappers: "
                    + ErrorText(parsedBitcode.takeError());
                return false;
            }
            for (const auto& [renamed, original] : renamedWrappers)
                if (llvm::GlobalValue* value = (*parsedBitcode)->getNamedValue(renamed))
                    value->setName(original);
            out.bitcode.clear();
            llvm::raw_string_ostream os(out.bitcode);
            llvm::WriteBitcodeToFile(**parsedBitcode, os);
            os.flush();
        }
    }
    if (harvested && !typeKey.empty() && !req.emitDefinitions)
    {
        impl_->typeResults[typeKey] = out;
        impl_->typeRoots[typeKey] = parsed->TUPart;
    }
    if (harvested && !typeKey.empty() && req.emitDefinitions)
    {
        auto prior = impl_->typeResults.find(typeKey);
        if (prior != impl_->typeResults.end())
        {
            cflat_cinterop::ExtractResult merged = prior->second;
            auto appendRecords = [&](const auto& source) {
                for (const auto& record : source)
                {
                    const bool exists = std::any_of(merged.records.begin(), merged.records.end(),
                        [&](const auto& old) {
                            return (!record.name.empty() && old.name == record.name)
                                || (!record.canonicalCtype.empty()
                                    && old.canonicalCtype == record.canonicalCtype);
                        });
                    if (exists)
                    {
                        for (auto& old : merged.records)
                            if ((!record.name.empty() && old.name == record.name)
                                || (!record.canonicalCtype.empty()
                                    && old.canonicalCtype == record.canonicalCtype))
                            {
                                old = record;
                                break;
                            }
                    }
                    else merged.records.push_back(record);
                }
            };
            auto appendSigs = [&](const auto& source) {
                for (const auto& sig : source)
                {
                    const bool exists = std::any_of(merged.sigs.begin(), merged.sigs.end(),
                        [&](const auto& old) {
                            return old.name == sig.name && old.linkageName == sig.linkageName;
                        });
                    if (!exists) merged.sigs.push_back(sig);
                }
            };
            auto appendTemplates = [&](const auto& source) {
                for (const auto& templ : source)
                {
                    const bool exists = std::any_of(merged.functionTemplates.begin(),
                                                    merged.functionTemplates.end(),
                        [&](const auto& old) {
                            return old.name == templ.name
                                && old.cxxSpelling == templ.cxxSpelling;
                        });
                    if (!exists) merged.functionTemplates.push_back(templ);
                }
            };
            appendRecords(out.records);
            appendSigs(out.sigs);
            appendTemplates(out.functionTemplates);
            merged.bitcode = std::move(out.bitcode);
            merged.emittedDefinitions = out.emittedDefinitions;
            merged.demandRecorded = out.demandRecorded;
            merged.demandReplayChunk = std::move(out.demandReplayChunk);
            if (!out.firstError.empty()) merged.firstError = std::move(out.firstError);
            if (!out.invalidCxxTypeRequestError.empty())
                merged.invalidCxxTypeRequestError = std::move(out.invalidCxxTypeRequestError);
            merged.droppedCxxDefaultWrappers.insert(
                merged.droppedCxxDefaultWrappers.end(),
                out.droppedCxxDefaultWrappers.begin(), out.droppedCxxDefaultWrappers.end());
            merged.weakPromoteSymbols.insert(merged.weakPromoteSymbols.end(),
                                             out.weakPromoteSymbols.begin(),
                                             out.weakPromoteSymbols.end());
            merged.weakPromotePerGroupSymbols.insert(merged.weakPromotePerGroupSymbols.end(),
                out.weakPromotePerGroupSymbols.begin(), out.weakPromotePerGroupSymbols.end());
            merged.localInlineAliases.insert(merged.localInlineAliases.end(),
                                             out.localInlineAliases.begin(),
                                             out.localInlineAliases.end());
            merged.localInlineDecls.insert(merged.localInlineDecls.end(),
                                           out.localInlineDecls.begin(), out.localInlineDecls.end());
            out = std::move(merged);
        }
    }
    if (harvested && !wrapperName.empty()) impl_->wrapperResults.emplace(wrapperName, out);
    return harvested;
}

bool CxxIncrementalGroup::LastRequestLeftState() const
{
    return impl_->lastRequestLeftState;
}

const std::string& CxxIncrementalGroup::LastRequestDiagnostics() const
{
    return impl_->lastDiagnostics;
}

const std::vector<CxxIncrementalGroup::DiagnosticGroup>&
CxxIncrementalGroup::LastRequestDiagnosticGroups() const
{
    return impl_->lastDiagnosticGroups;
}

bool CxxIncrementalGroup::LastRequestErrorsInsideSourceRange(std::string_view source,
                                                              std::string_view range) const
{
    if (!impl_->lastErrorsAllInInput || impl_->lastErrorInputLocations.empty() || range.empty())
        return false;
    const size_t start = source.rfind(range);
    if (start == std::string_view::npos)
        return false;
    const unsigned firstLine = 1 + std::count(source.begin(), source.begin() + start, '\n');
    const unsigned lastLine = firstLine + std::count(range.begin(), range.end(), '\n');
    for (const auto& [buffer, inputLine] : impl_->lastErrorInputLocations)
    {
        auto lineCount = impl_->lastInputBufferLineCounts.find(buffer);
        if (lineCount == impl_->lastInputBufferLineCounts.end()
            || inputLine == 0 || inputLine > lineCount->second
            || inputLine > lastLine - firstLine + 1)
            return false;
    }
    return true;
}

const std::vector<std::string>& CxxIncrementalGroup::LastRefusedConstructors() const
{
    return impl_->refusedConstructors;
}

unsigned CxxIncrementalGroup::DemandChunks() const
{
    return impl_->plan.recordedChunks;
}

std::vector<std::string> CxxIncrementalGroup::TakeLookupTaintedBodyKeys()
{
    std::vector<std::string> keys = std::move(impl_->lazy.lookupTaintedBodyKeys);
    impl_->lazy.lookupTaintedBodyKeys.clear();
    return keys;
}

void CxxIncrementalGroup::RestorePoisonedBodies(
    const std::vector<std::pair<std::string, std::string>>& verdicts,
    const std::map<std::string, std::vector<std::string>>& keys)
{
    for (const auto& [key, verdict] : verdicts)
    {
        impl_->lazy.replayedPoison.emplace(key, verdict);
        if (auto found = keys.find(key); found != keys.end())
            impl_->lazy.replayedPoisonKeys.emplace(key, found->second);
    }
}

const std::vector<std::string>& CxxIncrementalGroup::LastCheckKeys() const
{
    return impl_->lastCheckKeys;
}

void CxxIncrementalGroup::SetFailureScope(std::string scope)
{
    impl_->failureScope = std::move(scope);
}

int CxxIncrementalGroup::CheckDemand(const std::string& symbol, std::string& error)
{
    impl_->refusedConstructors.clear();
    impl_->lastCheckKeys.clear();
    std::string name = symbol;
    if (auto it = impl_->plan.renamed.find(name); it != impl_->plan.renamed.end())
        name = it->second;
    auto it = impl_->plan.bound.find(name);
    if (it == impl_->plan.bound.end()) return 0;
    clang::GlobalDecl global = clang::GlobalDecl::getFromOpaquePtr(it->second);
    if (auto* var = llvm::dyn_cast<clang::VarDecl>(global.getDecl()))
        if (auto failure = impl_->failedStaticInitializers.find(var);
            failure != impl_->failedStaticInitializers.end())
        {
            error = "clang: " + failure->second;
            return -1;
        }
    auto* fd = llvm::dyn_cast<clang::FunctionDecl>(global.getDecl());
    if (fd == nullptr) return 1;
    if (auto poisoned = impl_->poisoned.find(fd); poisoned != impl_->poisoned.end())
    {
        RevalidateFailedConstructor(fd);
        impl_->NoteRefusedConstructor(fd);
        auto cause = impl_->causes.find(fd);
        error = "clang: " + (cause == impl_->causes.end() || cause->second.empty()
            ? poisoned->second : cause->second);
        impl_->lastCheckKeys = impl_->lazy.KeysOf(fd);
        return -1;
    }
    DiagnosticScope diagnostics(impl_->interpreter->getCompilerInstance()->getDiagnostics());
    diagnostics.consumer.causes = &impl_->causes;
    diagnostics.consumer.sema = &impl_->interpreter->getCompilerInstance()->getSema();
    diagnostics.consumer.declKeys = &impl_->lazy.declKeys;
    diagnostics.consumer.failureScope = &impl_->failureScope;
    llvm::TimeTraceScope scope("CxxDemandCheck", name);
    std::string failure;
    impl_->lazy.plan = &impl_->plan;
    impl_->lazy.MaterializeReachable({fd}, failure);
    if (!impl_->lazy.vtableDeleteDiagnostic.empty())
    {
        error = "clang: " + impl_->lazy.vtableDeleteDiagnostic;
        impl_->lazy.vtableDeleteDiagnostic.clear();
        return -1;
    }
    if (const auto* method = llvm::dyn_cast<clang::CXXMethodDecl>(fd);
        method != nullptr
        && (llvm::isa<clang::CXXConstructorDecl>(method)
            || llvm::isa<clang::CXXDestructorDecl>(method)))
    {
        const clang::CXXRecordDecl* record = method->getParent()->getDefinition();
        const clang::CXXRecordDecl* canonical =
            record != nullptr ? record->getCanonicalDecl() : nullptr;
        const bool vtableCandidate = canonical != nullptr
            && std::any_of(impl_->plan.vtables.begin(), impl_->plan.vtables.end(),
                [&](const auto& entry) {
                    return entry.second != nullptr
                        && entry.second->getCanonicalDecl() == canonical;
                });
        if (vtableCandidate)
        {
            const std::string diagnostic = impl_->lazy.ResolveVTableDelete(record, true);
            if (!diagnostic.empty())
            {
                error = "clang: " + diagnostic;
                return -1;
            }
        }
    }
    if (failure.empty() && diagnostics.consumer.firstError.empty()) return 1;
    // Sema can instantiate a helper before the callee walk reaches it. Keep its cold verdict.
    if (impl_->lazy.poisonDiagnostic.empty())
        for (const auto* failed : diagnostics.consumer.failedFunctions)
            if (auto original = impl_->lazy.replayedPoison.find(BodyVerdictKey(failed));
                original != impl_->lazy.replayedPoison.end())
            {
                impl_->lazy.poisonDiagnostic = original->second;
                impl_->lazy.poisonSource = failed;
                break;
            }
    error = "clang: " + (diagnostics.consumer.allText.empty()
        ? (!impl_->lazy.poisonDiagnostic.empty() ? impl_->lazy.poisonDiagnostic
                                                : "failed to instantiate '" + failure + "'")
        : diagnostics.consumer.allText);
    // Only this check's own error groups, or the stored keys of the verdict it quotes.
    impl_->lastCheckKeys = !diagnostics.consumer.allText.empty()
        ? diagnostics.consumer.KeysSince(0)
        : !impl_->lazy.poisonDiagnostic.empty() ? impl_->lazy.KeysOf(impl_->lazy.poisonSource)
                                                : std::vector<std::string>{};
    for (const auto& key : impl_->lastCheckKeys)
        if (auto& keys = impl_->lazy.declKeys[fd];
            std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    for (const auto* failed : diagnostics.consumer.failedFunctions)
    {
        const auto cause = impl_->causes.find(failed);
        const std::string& first = cause == impl_->causes.end() || cause->second.empty()
            ? error.substr(7) : cause->second;
        impl_->lazy.replayedPoison.try_emplace(BodyVerdictKey(failed), first);
    }
    for (const auto* failed : diagnostics.consumer.failedFunctions)
    {
        auto cause = impl_->causes.find(failed);
        impl_->poisoned.emplace(failed, cause == impl_->causes.end() ? error.substr(7)
                                                                  : cause->second);
    }
    impl_->poisoned.emplace(fd, error.substr(7));
    for (const auto* failed : diagnostics.consumer.failedFunctions)
        RevalidateFailedConstructor(failed);
    RevalidateFailedConstructor(fd);
    impl_->NoteRefusedConstructor(impl_->lazy.poisonedDecl);
    for (const auto* failed : diagnostics.consumer.failedFunctions)
        impl_->NoteRefusedConstructor(failed);
    impl_->NoteRefusedConstructor(fd);
    return -1;
}

bool CxxIncrementalGroup::EmitDemandCompanion(const std::vector<std::string>& demand,
                                              std::string& bitcode,
                                              cflat_cinterop::CxxDemandStats& stats,
                                              std::string& error,
                                              llvm::LLVMContext* targetContext,
                                              std::unique_ptr<llvm::Module>* moduleOut)
{
    DiagnosticScope diagnostics(impl_->interpreter->getCompilerInstance()->getDiagnostics());
    LazyBodies& lazy = impl_->lazy;
    lazy.plan = &impl_->plan;
    unsigned parsed = 0;
    std::string failure;
    impl_->plan.materializeBody = [&](clang::FunctionDecl* fd) {
        if (lazy.Find(fd) == nullptr) return false;
        parsed += lazy.MaterializeReachable({fd}, failure);
        return lazy.Find(fd) == nullptr && !fd->isInvalidDecl();
    };
    impl_->plan.materializeReachable = [&](std::vector<const clang::FunctionDecl*> roots,
                                           std::string& bodyFailure,
                                           std::string& bodyDiagnostic,
                                           std::string& vtableDiagnostic) {
        parsed += lazy.MaterializeReachable(std::move(roots), failure);
        bodyFailure = failure;
        vtableDiagnostic = std::move(lazy.vtableDeleteDiagnostic);
        if (!failure.empty())
            bodyDiagnostic = diagnostics.consumer.firstErrorLocation.empty()
                ? diagnostics.consumer.firstError : diagnostics.consumer.firstErrorLocation;
        if (bodyDiagnostic.empty()) bodyDiagnostic = lazy.poisonDiagnostic;
        if (bodyDiagnostic.empty())
            for (const auto& [function, cause] : impl_->causes)
                if (function->getQualifiedNameAsString() == failure && !cause.empty())
                {
                    bodyDiagnostic = cause;
                    break;
                }
    };
    impl_->plan.dependencyDefinition = [this](const clang::Decl* decl) {
        return impl_->macroLayer.DependencyDeclaration(decl);
    };
    lazy.MarkPending(/*forCodeGen*/ true);
    const auto companionStart = std::chrono::steady_clock::now();
    const auto previousResolver = impl_->plan.resolveVTableDelete;
    impl_->plan.resolveVTableDelete = [this](const clang::CXXRecordDecl* record) {
        return impl_->lazy.ResolveVTableDelete(record, /*classSpecificOnly*/ true);
    };
    const bool ok = cflat_cinterop::EmitCxxDemandCompanion(
        *impl_->interpreter->getCompilerInstance(), impl_->plan, demand, &impl_->poisoned,
        impl_->verbose, bitcode, stats, error, targetContext, moduleOut);
    impl_->plan.resolveVTableDelete = previousResolver;
    lazy.MarkPending(/*forCodeGen*/ false);
    impl_->plan.materializeBody = nullptr;
    impl_->plan.materializeReachable = nullptr;
    impl_->plan.dependencyDefinition = nullptr;
    // The caller takes the keys (TakeLookupTaintedBodyKeys) and re-parses the group.
    if (!lazy.lookupTaintedBodyKeys.empty())
    {
        error = "lookup-tainted inline bodies need the group parsed in place";
        return false;
    }
    if (impl_->verbose)
    {
        const double companionMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - companionStart).count();
        std::cout << std::format("[verbose] C++ demand companion elapsed: {:.3f} ms\n",
                                 companionMs);
        std::cout << std::format("[verbose] C++ demand pass: {} deferred inline bod(ies) parsed, "
                                 "{} still deferred{}\n", parsed, lazy.bodies.size(),
                                 failure.empty() ? "" : ", '" + failure + "' did not compile");
    }
    if (!ok && error.empty()) error = diagnostics.consumer.firstError;
    else if (!ok && !diagnostics.consumer.firstError.empty()
             && error.find(diagnostics.consumer.firstError) == std::string::npos)
        error += ": " + diagnostics.consumer.firstError;
    return ok;
}


std::unordered_set<std::string> CxxIncrementalGroup::UnreachableFiles(
    const std::vector<std::string>& roots, const std::vector<std::string>& files) const
{
    std::unordered_set<std::string> result;
    clang::FileManager& fm = impl_->interpreter->getCompilerInstance()->getFileManager();
    std::string key;
    for (const std::string& root : roots) key += root + '\n';
    Impl::Reach& memo = impl_->reachMemo[key];
    if (memo.version != impl_->includeGraph.version || impl_->includeGraph.version == 0)
    {
        memo.reached.clear();
        memo.ok = ReachFromRoots(impl_->includeGraph, fm, roots, memo.reached);
        memo.version = impl_->includeGraph.version;
    }
    if (!memo.ok) return result;
    const std::unordered_set<const clang::FileEntry*>& reached = memo.reached;
    for (const std::string& file : files)
    {
        auto ref = fm.getOptionalFileRef(file);
        if (ref && impl_->includeGraph.targets.count(&ref->getFileEntry()) != 0
            && reached.count(&ref->getFileEntry()) == 0)
            result.insert(file);
    }
    return result;
}

std::vector<std::string> CxxIncrementalGroup::UsesOutsideRequestIncludes(
    const std::string& name, const std::string& source, bool* unbindable) const
{
    std::vector<std::string> result;
    if (unbindable != nullptr) *unbindable = false;
    clang::CompilerInstance& ci = *impl_->interpreter->getCompilerInstance();
    clang::Preprocessor& pp = ci.getPreprocessor();
    clang::SourceManager& sm = ci.getSourceManager();
    clang::ASTContext& context = ci.getASTContext();
    std::vector<std::string> roots;
    for (size_t pos = 0; pos < source.size();)
    {
        size_t end = source.find('\n', pos);
        if (end == std::string::npos) end = source.size();
        if (auto file = ResolveIncludeLine(pp, std::string_view(source.data() + pos, end - pos)))
            roots.push_back(file->getName().str());
        pos = end + 1;
    }
    if (roots.empty()) return result;
    std::string key;
    for (const std::string& root : roots) key += root + '\n';
    Impl::Reach& memo = impl_->reachMemo[key];
    if (memo.version != impl_->includeGraph.version || impl_->includeGraph.version == 0)
    {
        memo.reached.clear();
        memo.ok = ReachFromRoots(impl_->includeGraph, ci.getFileManager(), roots, memo.reached);
        memo.version = impl_->includeGraph.version;
    }
    // A root that is no header of this TU proves nothing: accept.
    if (!memo.ok) return result;
    // Every declaration the walked function names: callees, members, constructed and named types.
    struct UseWalk : clang::RecursiveASTVisitor<UseWalk>
    {
        std::vector<const clang::Decl*> uses;
        std::unordered_set<const clang::Decl*> adlFound;  // callees of calls that use ADL
        bool shouldVisitImplicitCode() const { return true; }
        bool shouldVisitTemplateInstantiations() const { return true; }
        void Note(const clang::Decl* decl) { if (decl != nullptr) uses.push_back(decl); }
        bool VisitDeclRefExpr(clang::DeclRefExpr* e)
        {
            Note(e->getDecl());
            Note(e->getFoundDecl());
            return true;
        }
        bool VisitCallExpr(clang::CallExpr* e)
        {
            if (!e->usesADL()) return true;
            if (auto* ref = llvm::dyn_cast<clang::DeclRefExpr>(e->getCallee()->IgnoreParenImpCasts()))
            {
                adlFound.insert(ref->getDecl());
                adlFound.insert(ref->getFoundDecl());
            }
            return true;
        }
        bool VisitMemberExpr(clang::MemberExpr* e)
        {
            Note(e->getMemberDecl());
            Note(e->getFoundDecl().getDecl());
            return true;
        }
        bool VisitCXXConstructExpr(clang::CXXConstructExpr* e)
        {
            Note(e->getConstructor());
            return true;
        }
        bool VisitTypeLoc(clang::TypeLoc loc)
        {
            const clang::Type* type = loc.getTypePtr();
            if (auto* typedefType = llvm::dyn_cast<clang::TypedefType>(type))
                Note(typedefType->getDecl());
            else if (auto* tag = type->getAsTagDecl())
                Note(tag);
            return true;
        }
    };
    // The header a declaration is written in; null for chunk text, predefines and builtins.
    auto headerOf = [&](const clang::Decl* decl) -> const clang::FileEntry* {
        const clang::SourceLocation loc = decl->getLocation();
        if (loc.isInvalid()) return nullptr;
        auto file = sm.getFileEntryRefForID(sm.getFileID(sm.getExpansionLoc(loc)));
        if (!file || impl_->includeGraph.targets.count(&file->getFileEntry()) == 0) return nullptr;
        return &file->getFileEntry();
    };
    /*
     * A use is the request's own when ANY redeclaration of what it names - of the template it
     * instantiates, if it is an implicit instantiation - is chunk text or a reached header: a
     * forward declaration the request's headers make is enough for its TU to compile the use.
     */
    auto AnyDeclarationReached = [&](const clang::Decl* use) {
        const clang::Decl* written = use;
        // KMPAREN: a builtin (`__builtin_memcpy`) needs no header; clang places its implicit
        // declaration at the first use, which can be a header another request brought in.
        if (auto* function = llvm::dyn_cast<clang::FunctionDecl>(use);
            function != nullptr && function->isImplicit() && function->getBuiltinID() != 0
            && !context.BuiltinInfo.isPredefinedLibFunction(function->getBuiltinID()))
            return true;
        if (auto* function = llvm::dyn_cast<clang::FunctionDecl>(use))
        {
            if (const clang::FunctionTemplateDecl* primary = function->getPrimaryTemplate())
                written = primary;
            else if (const clang::FunctionDecl* member = function->getInstantiatedFromMemberFunction())
                written = member;
        }
        else if (auto* spec = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(use);
                 spec != nullptr && !spec->isExplicitSpecialization())
            written = spec->getSpecializedTemplate();
        else if (auto* record = llvm::dyn_cast<clang::CXXRecordDecl>(use))
        {
            if (const clang::CXXRecordDecl* member = record->getInstantiatedFromMemberClass())
                written = member;
        }
        else if (auto* var = llvm::dyn_cast<clang::VarDecl>(use))
        {
            if (const clang::VarDecl* member = var->getInstantiatedFromStaticDataMember())
                written = member;
        }
        for (const clang::Decl* redecl : written->redecls())
        {
            const clang::FileEntry* header = headerOf(redecl);
            if (header == nullptr || memo.reached.count(header) != 0) return true;
        }
        return false;
    };
    std::vector<const clang::FunctionDecl*> work;
    std::unordered_set<const clang::Decl*> seen;
    for (clang::NamedDecl* found : context.getTranslationUnitDecl()->lookup(
             clang::DeclarationName(&context.Idents.get(name))))
        if (auto* function = llvm::dyn_cast<clang::FunctionDecl>(found);
            function != nullptr && headerOf(function) == nullptr && seen.insert(function).second)
            work.push_back(function);
    std::unordered_set<std::string> reported;
    while (!work.empty())
    {
        const clang::FunctionDecl* function = work.back();
        work.pop_back();
        UseWalk walk;
        walk.TraverseDecl(const_cast<clang::FunctionDecl*>(function));
        // A `<wrapper>_adl` scope helper calls through argument-dependent lookup only.
        const auto* scope = llvm::dyn_cast<clang::NamespaceDecl>(function->getEnclosingNamespaceContext());
        const bool adlHelper = scope != nullptr && scope->getName().ends_with("_adl");
        for (const clang::Decl* use : walk.uses)
        {
            const clang::FileEntry* header = headerOf(use);
            if (header == nullptr)
            {
                // A chunk-text helper (an ADL scope's call, a probe template) is the request's too.
                if (auto* helper = llvm::dyn_cast<clang::FunctionDecl>(use);
                    helper != nullptr && seen.insert(helper).second)
                    work.push_back(helper);
                continue;
            }
            if (AnyDeclarationReached(use)) continue;
            const auto* named = llvm::dyn_cast<clang::NamedDecl>(use);
            // No reached declaration of that name in its scope: the request's own TU cannot bind
            // it either. ADL results are exempt: another associated namespace may declare one.
            if (unbindable != nullptr && named != nullptr && !*unbindable && !adlHelper
                && named->getDeclName().isIdentifier() && walk.adlFound.count(use) == 0)
            {
                bool alternative = false;
                for (const clang::NamedDecl* other :
                     named->getDeclContext()->getRedeclContext()->lookup(named->getDeclName()))
                    if (AnyDeclarationReached(other)) { alternative = true; break; }
                *unbindable = !alternative;
            }
            std::string line = std::format(
                "{} ({})", named != nullptr ? named->getQualifiedNameAsString() : std::string("?"),
                llvm::sys::path::filename(sm.getFilename(sm.getExpansionLoc(use->getLocation())))
                    .str());
            if (reported.insert(line).second) result.push_back(std::move(line));
        }
    }
    return result;
}
