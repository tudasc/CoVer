module;

#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/DeclBase.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclarationName.h>
#include <clang/AST/TypeBase.h>
#include <clang/Basic/IdentifierTable.h>
#include <clang/Basic/SourceLocation.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/Specifiers.h>
#include <llvm/ADT/RewriteBuffer.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <clang/AST/Decl.h>
#include <clang/AST/Mangle.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Rewrite/Core/Rewriter.h>
#include <clang/Lex/Lexer.h>
#include <llvm/Support/ErrorHandling.h>

#include "ContractTree.hpp"

export module ContractConverter;
import std;
import ContractDataExtractor;
import ContractInfo;

using namespace clang;
using namespace llvm;
using namespace ContractTree;

namespace {

CompilerInstance* CI;

struct DeclModifiers {
    std::map<std::string,std::set<int>> CallSentinels;
    std::set<std::string> PreCallChecks;
    std::set<std::string> PostAllocProcessing;
    std::set<std::string> PostFreeProcessing;
    std::set<std::string> PostCallPending;
    std::set<std::string> PostCallRemovals;
};

std::string PostCallChecks;
std::set<FileID> ContractFiles;
std::set<std::string> PostCallFlags;
std::set<std::string> PostCallStores;
int PostIdxMax = 0;

struct ReleaseInfo {
    std::set<FunctionDecl const*> forbFuncs;
    // Release function, and the statements dropping the supplier callsites it releases
    std::map<FunctionDecl const*, std::set<std::string>> relFuncs;
    std::string relStr;
};
std::map<FunctionDecl const*, ReleaseInfo> ReleaseChecks;

// One sentinel a forbidden function has to clear when it violates an obligation
struct ReleaseResponsibility {
    FunctionDecl const* supplier;
    std::string sentinel;
    std::string concrete;
    std::string store;
    std::vector<std::string> queries;
    auto operator<=>(ReleaseResponsibility const&) const = default;
};
std::map<FunctionDecl const*, std::set<ReleaseResponsibility>> ReleaseResponsibilities;
int ReleaseIdxMax = 0;

#define LOC_PRIOR_SEMI(CI, SM, decl) (Lexer::getLocForEndOfToken(SM.getExpansionRange(decl->getSourceRange()).getEnd(), 0, SM, CI->getASTContext().getLangOpts()))

constexpr std::string_view COVER_OPTMP_PREFIX = "COVER_TMP_";

std::map<FunctionDecl const*,DeclModifiers> DeclToMods;
std::map<FunctionDecl const*,std::string> DeclToPreConds;

std::set<std::string> ContractVars;

FunctionDecl* memRF;
FunctionDecl* memWF;

std::optional<std::set<std::string>> UsedFuncs;
std::optional<std::string> CoverageRefs;

// Copied from ContractManager
const std::vector<std::shared_ptr<ContractExpression>> linearizeContractFormula(const std::shared_ptr<ContractFormula> contrF) {
    if (contrF->Children.empty()) {
        return { std::static_pointer_cast<ContractExpression>(contrF) };
    }
    std::vector<std::shared_ptr<ContractExpression>> exprs;
    for (std::shared_ptr<ContractFormula> form : contrF->Children ) {
        std::vector<std::shared_ptr<ContractExpression>> linChild = linearizeContractFormula(form);
        exprs.insert( exprs.end(), linChild.begin(), linChild.end() );
    }
    return exprs;
}

FunctionDecl* lookupDecl(std::string target) {
    IdentifierInfo& II = CI->getASTContext().Idents.get(target);
    DeclarationName DN(&II);
    auto res = CI->getASTContext().getTranslationUnitDecl()->lookup(DN);
    for (NamedDecl* ND : res) {
        if (FunctionDecl* FD = dyn_cast<FunctionDecl>(ND)) {
            // Only rewrites of the contract files are output, and the contracts are keyed by their declaration
            // there. The canonical decl is usually the one of the library header (e.g. shmem.h), so prefer
            // the contract file redeclaration, ideally the one carrying the contract
            SourceManager const& SM = CI->getSourceManager();
            FunctionDecl* inContractFile = nullptr;
            for (FunctionDecl* RD : FD->redecls()) {
                if (!ContractFiles.contains(SM.getFileID(SM.getExpansionLoc(RD->getLocation())))) continue;
                if (AnnotateAttr const* AA = RD->getAttr<AnnotateAttr>(); AA && !AA->isInherited()) return RD;
                if (!inContractFile) inContractFile = RD;
            }
            return inContractFile ? inContractFile : FD->getCanonicalDecl();
        }
    }
    return nullptr;
}

std::string getMangledName(const NamedDecl *ND, ASTContext &Ctx) {
  std::unique_ptr<MangleContext> MC(Ctx.createMangleContext());

  // Some decls shouldn't be mangled (e.g. extern "C", main).
  if (!MC->shouldMangleDeclName(ND))
    return ND->getNameAsString();

  std::string Mangled;
  llvm::raw_string_ostream OS(Mangled);

  if (const auto *CtorD = dyn_cast<CXXConstructorDecl>(ND))
    MC->mangleName(GlobalDecl(CtorD, Ctor_Complete), OS);
  else if (const auto *DtorD = dyn_cast<CXXDestructorDecl>(ND))
    MC->mangleName(GlobalDecl(DtorD, Dtor_Complete), OS);
  else
    MC->mangleName(GlobalDecl(ND), OS);

  return OS.str();
}

// A function the program never calls never records a callsite, so checks depending on one hold trivially
bool isUsed(FunctionDecl const* decl) {
    if (!UsedFuncs || decl->getNameAsString().starts_with("CoVer_")) return true;
    return UsedFuncs->contains("CoVer_Wrapper_" + getMangledName(decl, CI->getASTContext()));
}

std::string buildForwardingCall(FunctionDecl const* decl,
                                ASTContext const& Ctx) {
  std::string Args;
  std::string sep;
  for (ParmVarDecl const* param : decl->parameters()) {
    Args += sep + param->getNameAsString();
    sep = ", ";
  }

  std::string Prefix;
  std::string Name;

  if (CXXMethodDecl const* MD = dyn_cast<CXXMethodDecl>(decl)) {
    if (MD->isStatic()) {
      // Static method: qualified name is directly callable.
      llvm::raw_string_ostream OS(Name);
      MD->getNameForDiagnostic(OS, Ctx.getPrintingPolicy(),
                               /*Qualified=*/true);
      OS.flush();
    } else {
        Prefix= "this->";
        Name = MD->getNameAsString();
    }
  } else {
    // Free function: fully-qualified name.
    llvm::raw_string_ostream OS(Name);
    decl->getNameForDiagnostic(OS, Ctx.getPrintingPolicy(),
                                 /*Qualified=*/true);
    OS.flush();
  }

  return Name + "(" + Args + ");";
}

std::string comparatorToString(Comparator const& comp) {
    switch (comp) {
        case NEQ: return "!=";
        case GT: return ">";
        case GTEQ: return ">=";
        case LT: return "<";
        case LTEQ: return "<=";
        case EXEQ: return "==";
        case EQ: return "==";
    }
}

std::set<FunctionDecl const*> getCallOpTgts(std::shared_ptr<CallOperation const> const& cOP, ContractInfo const& DB, bool createSentinels) {
    if (cOP->type() == FormulaType::CALL) {
        FunctionDecl const* target_func = lookupDecl(cOP->Function);
        if (target_func && createSentinels) DeclToMods[target_func].CallSentinels[cOP->Function] = {};
        if (target_func) return {target_func};
        else return {};
    } else {
        if (createSentinels) {
            for (FunctionDecl const* target : DB.TagsToDecl.at(cOP->Function)) {
                std::set<int> indices;
                for (TagUnit const& tag : DB.DeclToTags.at(target)) {
                    if (tag.tag != cOP->Function) continue;
                    if (tag.param) indices.insert(*tag.param);
                }
                DeclToMods[target].CallSentinels[cOP->Function] = indices;
            }
        }
        return DB.TagsToDecl.at(cOP->Function);
    }
}

// Text as a C++ string literal, e.g. a subformula or a file name
std::string toLiteral(std::string_view str) {
    std::string res = "\"";
    for (char c : str) {
        if (c == '"' || c == '\\') res += '\\';
        res += c;
    }
    return res + "\"";
}

// Relevant locations for the coverage check (Templates/Coverage.cpp), from the static analysis report
// preprocessed by the wrapper into lines of "file\tline\ttype"
std::string createCoverageRefsStr() {
    std::string res = "\n// Relevant locations of the static analysis report\n";
    res += std::string("bool cover_coverage::has_report() { return ") + (CoverageRefs ? "true" : "false") + "; }\n";
    res += "std::span<cover_coverage::Reference const> cover_coverage::references() {\n";

    std::string entries;
    if (CoverageRefs) {
        std::ifstream in(*CoverageRefs);
        if (!in) errs() << "Could not open coverage references " << *CoverageRefs << ", no locations will be checked!\n";
        for (std::string line; std::getline(in, line);) {
            std::size_t const file_end = line.find('\t');
            std::size_t const line_end = line.find('\t', file_end == std::string::npos ? file_end : file_end + 1);
            if (line_end == std::string::npos) continue;
            entries += "        {" + toLiteral(line.substr(0, file_end)) + ", " + line.substr(file_end + 1, line_end - file_end - 1) + ", " + toLiteral(line.substr(line_end + 1)) + "},\n";
        }
    }

    if (entries.empty()) return res + "    return {};\n}\n";
    return res + "    static constexpr Reference refs[] = {\n" + entries + "    };\n    return refs;\n}\n";
}

std::string termArgs(ContractFormula const& form, std::string_view kind) {
    std::string formula = form.ExprStr;
    if (!form.Message) return toLiteral(std::string(kind) + "{" + formula + "}");
    return toLiteral(std::string(kind) + "{" + formula + "}") + ", \"" + *form.Message + "\"";
}

// Largest parameter count recording into each store
std::map<std::string, unsigned> StoreArity;

std::string createCallsiteParamStr(FunctionDecl const* decl, std::string name, std::set<int> indices) {
    StoreArity[name] = std::max(StoreArity[name], decl->getNumParams());

    std::string res;
    res += ("    " + COVER_OPTMP_PREFIX + "Callsites_" + name + ".addCallsite({").str();
    for (int i = 0; i+1 < decl->getNumParams(); i++) {
        res += "(uintptr_t)" + decl->getParamDecl(i)->getNameAsString() + ", ";
    }
    if (decl->getNumParams() != 0) res += "(uintptr_t)" + decl->getParamDecl(decl->getNumParams() - 1)->getNameAsString();

    // Tag positions
    std::string tagBits = "0b0";
    if (!indices.empty()) {
        tagBits = "0b" + std::string(*indices.rbegin() + 1, '0');
        for (int idx : indices) tagBits[tagBits.size() - 1 - idx] = '1';
    }
    res += "}, " + tagBits + ");\n";
    return res;
}

// Drop the supplier callsites in store released by a call to relDecl
std::string createReleaseStr(FunctionDecl const* relDecl, CallOperation const& rcOp, std::string const& store, ContractInfo const& DB) {
    if (rcOp.Params.empty()) return "    " + store + ".clear();\n";
    std::string res;
    for (CallParam const& param : rcOp.Params) {
        std::vector<int> callIndices;
        if (!param.callPisTagVar) {
            callIndices.push_back(param.callP);
        } else {
            for (TagUnit const& tag : DB.DeclToTags.at(relDecl)) {
                if (tag.tag == rcOp.Function && tag.param) callIndices.push_back(*tag.param);
            }
        }
        for (int callIdx : callIndices) {
            res += "    " + store + ".eraseOnMatchContrParam(" + std::to_string(param.contrP) + ", (uintptr_t)" + relDecl->getParamDecl(callIdx)->getNameAsString() + ", " + std::to_string((int)param.contrParamAccess) + ");\n";
        }
    }
    return res;
}

enum struct ConstructMode { PRE, POSTCALL, RELEASE };
std::string constructFormula(std::shared_ptr<ContractFormula> const& form, ConstructMode mode, FunctionDecl const* decl, ContractInfo const& DB) {
    if (form->Children.empty()) {
        std::shared_ptr<ContractExpression> expr = std::static_pointer_cast<ContractExpression>(form);
        switch (expr->OP->type()) {
            case FormulaType::AND:
            case FormulaType::OR:
            case FormulaType::XOR:
                llvm_unreachable("Unexpected connective in expression!");
                break;
            case FormulaType::RWOP:
            case FormulaType::READ:
            case FormulaType::WRITE:
                llvm_unreachable("Unexpected memoryop in expression!");
                break;
            case FormulaType::ALLOC: {
                std::shared_ptr<AllocOperation const> aOP = std::static_pointer_cast<AllocOperation const>(expr->OP);
                if (mode == ConstructMode::PRE) {
                    return ("TERM(" + COVER_OPTMP_PREFIX + "Allocs.contains((std::uintptr_t)" + decl->getParamDecl(aOP->contrP)->getNameAsString() + "), ").str() + termArgs(*expr, "PRE") + ")";
                } else {
                    std::string base_ptr = aOP->contrP == 99 ? "_ret" : decl->getParamDecl(aOP->contrP)->getNameAsString();
                    std::string allocSizeStr;
                    std::shared_ptr<MathExpr> cur = aOP->size;
                    while (cur) {
                        std::string value = cur->isArg ? decl->getParamDecl(cur->value)->getNameAsString() : std::to_string(cur->value);
                        allocSizeStr += value;
                        if (cur->type == MathType::UNARY_VALUE) break;
                        allocSizeStr += "*";
                        cur = cur->other;
                    }
                    std::string storeAlloc = ("    " + COVER_OPTMP_PREFIX + "Allocs.insert((std::uintptr_t)" + (aOP->contrParamAccess == ParamAccess::DEREF ? "*(void**)" : "") + base_ptr + ", (std::uintptr_t)" + allocSizeStr + ");").str();
                    DeclToMods[decl].PostAllocProcessing.insert(storeAlloc);
                    return "true";
                }
                break;
            }
            case FormulaType::FREE:
                if (mode == ConstructMode::PRE) {
                    llvm_unreachable("Did not expect freeop in precondition!");
                } else {
                    std::shared_ptr<FreeOperation const> fOP = std::static_pointer_cast<FreeOperation const>(expr->OP);
                    std::string base_ptr = fOP->contrP == 99 ? "_ret" : decl->getParamDecl(fOP->contrP)->getNameAsString();
                    std::string eraseCall = ("    " + COVER_OPTMP_PREFIX + "Allocs.erase((std::uintptr_t)" + base_ptr + ");").str();
                    DeclToMods[decl].PostFreeProcessing.insert(eraseCall);
                    return "true";
                }
                break;
            case FormulaType::CALL:
            case FormulaType::CALLTAG: {
                std::shared_ptr<CallOperation const> cOP = std::static_pointer_cast<CallOperation const>(expr->OP);
                if (mode == ConstructMode::PRE) {
                    getCallOpTgts(cOP, DB, true);
                    DeclToMods[decl].PreCallChecks.insert(cOP->Function);
                    // Currently building precond, so need to return the sentinel as the boolean expr
                    std::string callCheck = (COVER_OPTMP_PREFIX + "Callsites_" + cOP->Function).str();
                    // Also check params
                    for (CallParam const& param : cOP->Params) {
                        callCheck += (" && " + COVER_OPTMP_PREFIX + "Callsites_" + cOP->Function).str();
                        if (!param.callPisTagVar) {
                            callCheck += ".checkMatchParam(" + std::to_string(param.callP) + ", (uintptr_t)" + decl->getParamDecl(param.contrP)->getNameAsString();
                        } else {
                            callCheck += ".checkMatchTag((uintptr_t)" + decl->getParamDecl(param.contrP)->getNameAsString();
                        }
                        callCheck += ", " + std::to_string((int)param.contrParamAccess) + ")";
                    }
                    return "TERM(" + callCheck + ", " + termArgs(*expr, "PRE") + ")";
                } else if (mode == ConstructMode::POSTCALL) {
                    // Each supplier call stays pending until a later target call satisfies it
                    std::string const id = std::to_string(PostIdxMax++);
                    std::string pending;
                    if (cOP->Params.empty()) {
                        // Any target call satisfies every pending call, so a flag suffices
                        pending = (COVER_OPTMP_PREFIX + "PostPending_" + id).str();
                        PostCallFlags.insert(pending);
                        DeclToMods[decl].PostCallPending.insert("    " + pending + " = true;\n");
                    } else {
                        std::string const storeName = "POST_" + id;
                        pending = (COVER_OPTMP_PREFIX + "Callsites_" + storeName).str();
                        PostCallStores.insert(storeName);
                        DeclToMods[decl].PostCallPending.insert(createCallsiteParamStr(decl, storeName, {}));
                    }
                    for (FunctionDecl const* target : getCallOpTgts(cOP, DB, false)) {
                        std::string const removal = cOP->Params.empty() ? "    " + pending + " = false;\n" : createReleaseStr(target, *cOP, pending, DB);
                        DeclToMods[target].PostCallRemovals.insert(removal);
                    }
                    return "TERM(!" + pending + ", " + termArgs(*expr, "POST") + ")";
                } else return "true";
                break;
            }
            case FormulaType::RELEASE: {
                if (mode == ConstructMode::PRE) llvm_unreachable("Unexpected releaseOp in precondition!");
                if (mode == ConstructMode::POSTCALL) return "true"; // Dont interfere here, current return will be used for supplier not forbop
                std::shared_ptr<ReleaseOperation const> rOP = std::static_pointer_cast<ReleaseOperation const>(expr->OP);
                std::string forbID = "(CoVer_RelCheck_" + std::to_string(ReleaseIdxMax++) + ")";
                std::string store = (COVER_OPTMP_PREFIX + "Callsites_REL" + decl->getNameAsString()).str();
                switch (rOP->Forbidden->type()) {
                    case FormulaType::READ:
                    case FormulaType::WRITE: {
                        FunctionDecl const* forbDecl = rOP->Forbidden->type() == FormulaType::READ ? memRF : memWF;
                        std::shared_ptr<RWOperation const> rwOP = std::static_pointer_cast<RWOperation const>(rOP->Forbidden);
                        ReleaseChecks[decl].forbFuncs.insert(forbDecl);
                        std::string query = store + ".checkMatchParam(" + std::to_string(rwOP->contrP) + ", (uintptr_t)ptr, " + std::to_string((int)ParamAccess::NORMAL) + ")";
                        ReleaseResponsibilities[forbDecl].insert({decl, forbID, "!" + query, store, {query}});
                        break;
                    }
                    case FormulaType::CALL:
                    case FormulaType::CALLTAG: {
                        std::shared_ptr<CallOperation const> forbCallOp = std::static_pointer_cast<CallOperation const>(rOP->Forbidden);
                        std::set<FunctionDecl const*> forbDecls = getCallOpTgts(forbCallOp, DB, false);
                        ReleaseChecks[decl].forbFuncs.insert(forbDecls.begin(), forbDecls.end());
                        for (FunctionDecl const* forbDecl : forbDecls) {
                            std::string concrete = "false";
                            std::vector<std::string> queries;
                            for (CallParam const& param : forbCallOp->Params) {
                                std::string query = store + ".checkMatchContrParam(" + std::to_string(param.contrP) + ", (uintptr_t)";
                                if (!param.callPisTagVar) {
                                    query += forbDecl->getParamDecl(param.callP)->getNameAsString();
                                } else {
                                    int tagIdx = -1;
                                    for (TagUnit const& tag : DB.DeclToTags.at(forbDecl)) {
                                        if (tag.tag != forbCallOp->Function) continue;
                                        tagIdx = *tag.param;
                                        break;
                                    }
                                    query += forbDecl->getParamDecl(tagIdx)->getNameAsString();
                                }
                                query += ", " + std::to_string((int)param.contrParamAccess) + ")";
                                queries.push_back(query);
                                concrete += " || !" + query;
                            }
                            ReleaseResponsibilities[forbDecl].insert({decl, forbID, concrete, queries.empty() ? "" : store, queries});
                        }
                        break;
                    }
                    default: llvm_unreachable("Unexpected forbidden operation!");
                }
                // For relop, dont need sentinels. They just need to delete the matching funccalls on match
                std::shared_ptr<CallOperation const> rcOp = std::static_pointer_cast<CallOperation const>(rOP->Until);
                for (FunctionDecl const* relDecl : getCallOpTgts(rcOp, DB, false))
                    ReleaseChecks[decl].relFuncs[relDecl].insert(createReleaseStr(relDecl, *rcOp, store, DB));
                return "TERM(" + forbID + ", " + termArgs(*expr, "POST") + ")";
            }
            case FormulaType::PARAM: {
                std::shared_ptr<ParamOperation const> pOP = std::static_pointer_cast<ParamOperation const>(expr->OP);
                if (mode == ConstructMode::PRE) {
                    std::string exceptions;
                    std::string paramreq_str;
                    std::string callVal = decl->getParamDecl(pOP->idx)->getNameAsString();
                    for (ParamRequirement const& req : pOP->reqs) {
                        std::string compstr = comparatorToString(req.comp);
                        std::string compVal = req.value;
                        if (req.isArg) compVal = decl->getParamDecl(std::stoi(req.value))->getNameAsString();
                        else if (DB.ContractValToGlobal.contains(req.value)) compVal = "(" + decl->getParamDecl(pOP->idx)->getType().getAsString() + ")(uintptr_t)" + DB.ContractValToGlobal.at(req.value) + ".value";
                        if (!req.isArg) ContractVars.insert(req.value);
                        if (req.comp == Comparator::EXEQ) {
                            exceptions += callVal + compstr + compVal + " || ";
                        } else {
                            paramreq_str += callVal + compstr + compVal + " && ";
                        }
                    }
                    return "TERM(((" + exceptions + " false) || (" + paramreq_str + " true)), " + termArgs(*expr, "PRE") + ")";
                } else {
                    llvm_unreachable("Unexpected ParamOp in postcondition!\n");
                }
                break;
            }
        }
    } else {
        std::string sep = "";
        std::string postfix = "";
        switch (form->type) {
            case FormulaType::AND:
                sep = "&&";
                break;
            case FormulaType::OR:
                sep = "||";
                break;
            case FormulaType::XOR:
                sep = "+";
                postfix = " == 1";
                break;
            default:
                llvm_unreachable("Non-connective type with no children!");
                break;
        }
        std::string_view act_sep;
        std::string res;
        for (std::shared_ptr<ContractFormula> child : form->Children) {
            res += act_sep + constructFormula(child, mode, decl, DB);
            act_sep = sep;
        }
        std::string group = "(" + res + postfix + ")";
        if (!form->Message) return group;
        return "TERM(" + group + ", " + termArgs(*form, mode == ConstructMode::PRE ? "PRE" : "POST") + ")";
    }
}

// Group release responsibilities by store for efficiency
std::string createReleaseBodyStr(std::set<ReleaseResponsibility> const& resps) {
    std::string res;

    std::map<std::string, std::vector<ReleaseResponsibility const*>> byStore;
    for (ReleaseResponsibility const& resp : resps) {
        if (!isUsed(resp.supplier)) continue;
        if (resp.store.empty()) res += "    if (!(" + resp.concrete + ")) " + resp.sentinel + " = 0;\n";
        else byStore[resp.store].push_back(&resp);
    }

    for (auto const& [store, group] : byStore) {
        std::map<std::string, std::string> queryVar;
        std::string decls, updates;
        for (ReleaseResponsibility const* resp : group) {
            std::string concrete = resp->concrete;
            for (std::string const& query : resp->queries) {
                auto [it, isNew] = queryVar.try_emplace(query, "cover_relq_" + std::to_string(queryVar.size()));
                if (isNew) decls += "        bool const " + it->second + " = " + query + ";\n";
                for (std::size_t pos; (pos = concrete.find(query)) != std::string::npos;)
                    concrete.replace(pos, query.size(), it->second);
            }
            updates += "        if (!(" + concrete + ")) " + resp->sentinel + " = 0;\n";
        }
        res += "    if (" + store + ") {\n" + decls + updates + "    }\n";
    }

    return res;
}

void performOutput(std::string output_path) {
    SourceManager& SM = CI->getSourceManager();
    Rewriter R(SM, CI->getLangOpts());

    std::filesystem::create_directories(output_path);

    std::set<std::string> sentinel_strs;
    std::set<FunctionDecl const*> declRename;
    std::map<FunctionDecl const*,std::string> functionBodiesPre;
    std::map<FunctionDecl const*,std::string> functionBodiesPost;

    // Release checks must happen first, before adding callsite
    // Otherwise might cause FP due to same call being forb
    for (auto const& [forbDecl, resps] : ReleaseResponsibilities)
        functionBodiesPre[forbDecl] += createReleaseBodyStr(resps);

    // Apply modifications per declaration
    for (auto& [decl, mods] : DeclToMods) {
        declRename.insert(decl);

        // Satisfy pending postcalls before this call becomes pending itself, so it cannot satisfy itself
        for (std::string const& removal : mods.PostCallRemovals) functionBodiesPre[decl] += removal;

        // PreCallSentinel needs wrap + set of sentinel value + decl of sentinel value
        if (!mods.CallSentinels.empty()) {
            for (std::pair<std::string,std::set<int>> sentinel : mods.CallSentinels) {
                sentinel_strs.insert(sentinel.first);
                functionBodiesPre[decl] += createCallsiteParamStr(decl, sentinel.first, sentinel.second);
            }
        }

        // PostCallPending marks this call as pending until a matching postcall target is called
        for (std::string const& pending : mods.PostCallPending) functionBodiesPre[decl] += pending;

        // PostFreeProcessing removes alloc'd value
        if (!mods.PostFreeProcessing.empty()) {            
            for (std::string removeAlloc : mods.PostFreeProcessing) {
                functionBodiesPost[decl] += removeAlloc + "\n";
            }
        }

        // PostAllocProcessing needs to compute alloc size and store it
        if (!mods.PostAllocProcessing.empty()) {
            for (std::string storeAlloc : mods.PostAllocProcessing) {
                functionBodiesPost[decl] += storeAlloc + "\n";
            }
        }
    }

    // Add contracts to forbidden funcs for release
    for (auto const& [supplier, info] : ReleaseChecks) {
        if (!isUsed(supplier)) continue;
        declRename.insert(supplier);
        functionBodiesPre[supplier] += createCallsiteParamStr(supplier, "REL" + supplier->getNameAsString(), {});
        sentinel_strs.insert("REL" + supplier->getNameAsString());
        for (FunctionDecl const* forbDecl : info.forbFuncs) {
            std::string concrete_templ = info.relStr;
            for (ReleaseResponsibility const& resp : ReleaseResponsibilities[forbDecl]) {
                if (std::size_t pos = concrete_templ.find(resp.sentinel); pos != std::string::npos)
                    concrete_templ.replace(pos, resp.sentinel.size(), resp.concrete);
            }
            if (!DeclToPreConds[forbDecl].empty()) DeclToPreConds[forbDecl] += " && ";
            DeclToPreConds[forbDecl] += ("(!" + COVER_OPTMP_PREFIX + "Callsites_REL" + supplier->getNameAsString() + " || " + concrete_templ + ")").str();
        }
        for (auto const& [relF, releaseStrs] : info.relFuncs) {
            declRename.insert(relF);
            for (std::string const& releaseStr : releaseStrs) functionBodiesPost[relF] += releaseStr;
        }
    }

    // Also wrap all funcs that have a precond/postcond
    for (FunctionDecl const* decl : DeclToPreConds | std::views::keys) declRename.insert(decl);

    // The backend pass renames the original main to CoVer_RealMain and this one to main
    // The coverage check (Templates/Coverage.cpp) exits before the program runs, skipping the postcall checks
    std::string mainFunc = "\nextern \"C\" int CoVer_RealMain(int argc, char** argv);\n"
                           "void cover_handle_coverage_args(int argc, char** argv);\n"
                           "extern \"C\" int CoVer_GeneratedMain(int argc, char** argv)";
    if (!PostCallChecks.empty()) {
        // Need to check for postcalls
        mainFunc += " post(cr::check{}(" + PostCallChecks + "))";
    }
    mainFunc += " { cover_handle_coverage_args(argc, argv); int rc = CoVer_RealMain(argc, argv); COVER_EXIT_SENTINEL = 1; return rc; }\n";
    R.InsertTextAfter(SM.getLocForEndOfFile(SM.getMainFileID()), mainFunc);

    // Memory instr func
    std::string memFuncs;
    for (FunctionDecl* memDecl : {memRF, memWF}) {
        memFuncs += "\nextern \"C\" [[gnu::no_stack_protector]] void " + memDecl->getNameAsString() + "(uintptr_t ptr)";
        if (DeclToPreConds.contains(memDecl)) memFuncs += " pre(cr::check{}(" + DeclToPreConds[memDecl] + "))";
        memFuncs += ";\nextern \"C\" [[gnu::no_stack_protector]] void " + memDecl->getNameAsString() + "(uintptr_t ptr) {\n";
        memFuncs += functionBodiesPre[memDecl] + "\n" + functionBodiesPost[memDecl] + "}\n";
    }
    R.InsertTextAfter(SM.getLocForEndOfFile(SM.getMainFileID()), memFuncs);

    // Add global sentinel values and operation stores
    R.InsertTextBefore(SM.getLocForStartOfFile(SM.getMainFileID()), "#include <cstdint>\n");
    R.InsertTextBefore(SM.getLocForStartOfFile(SM.getMainFileID()), "#include <map>\n");
    R.InsertTextAfter(SM.getLocForStartOfFile(SM.getMainFileID()), "int8_t COVER_EXIT_SENTINEL = 0;\n");
    R.InsertTextAfter(SM.getLocForStartOfFile(SM.getMainFileID()), ("range_set " + COVER_OPTMP_PREFIX + "Allocs" + ";\n").str());
    sentinel_strs.insert(PostCallStores.begin(), PostCallStores.end());
    for (std::string sentinel : sentinel_strs) {
        R.InsertTextAfter(SM.getLocForStartOfFile(SM.getMainFileID()), "FuncCallsites<" + std::to_string(StoreArity[sentinel]) + "> " + std::string(COVER_OPTMP_PREFIX) + "Callsites_" + sentinel + ";\n");
    }
    for (std::string const& flag : PostCallFlags) {
        R.InsertTextAfter(SM.getLocForStartOfFile(SM.getMainFileID()), "bool " + flag + " = false;\n");
    }
    // Add sentinels for release
    for (int i = 0; i < ReleaseIdxMax; i++) {
        R.InsertTextAfter(SM.getLocForStartOfFile(SM.getMainFileID()), "int8_t CoVer_RelCheck_" + std::to_string(i) + " = 1;\n");
    }

    // Rename functions to wrapper names, add call to orig, and add empty braces to turn into definition
    // Also, generate wrapfile
    std::ofstream backendfile(output_path + "/cover_wrapfile");
    for (FunctionDecl const* decl : declRename) {
        // Skip here, mem is handled specially above
        if (decl->getNameAsString().starts_with("CoVer_Mem")) continue;

        // Remove CoVer contract annotation, if it exists
        if (AnnotateAttr* AA = decl->getAttr<AnnotateAttr>())
            R.RemoveText(SM.getExpansionRange(AA->getRange()));

        functionBodiesPre[decl];
        functionBodiesPost[decl];
        std::string mangledName = getMangledName(decl, CI->getASTContext());
        backendfile << mangledName << "\n";

        // The wrapfile always lists every candidate, but unused ones get no wrapper
        if (!isUsed(decl)) continue;

        // Remove function definition
        if (decl->isThisDeclarationADefinition()) {
            SourceRange range = decl->getBody()->getSourceRange();
            SourceLocation end = Lexer::getLocForEndOfToken( range.getEnd(), 0, R.getSourceMgr(), R.getLangOpts());
            R.RemoveText(SourceRange(range.getBegin(), end));
        }

        // Rename to wrapper func
        R.ReplaceText(decl->getNameInfo().getSourceRange(), "CoVer_Wrapper_" + mangledName);

        // Get declaration and insert with asm + contract
        std::string decl_str = R.getRewrittenText(SM.getExpansionRange(decl->getSourceRange()));
        std::stringstream rewriteDeclStr;
        // A wrapper with C++ linkage whose signature uses a type without linkage (e.g. users of an unnamed struct)
        // gets internal linkage, use extern "C" to work around this and avoid undef symbol errors
        if (!isa<CXXMethodDecl>(decl) && !decl->isTemplated() && decl->getStorageClass() != SC_Static) rewriteDeclStr << "extern \"C\" ";
        rewriteDeclStr << decl_str;
        if (DeclToPreConds.contains(decl)) rewriteDeclStr << " pre(cr::check{}(" << DeclToPreConds[decl] << "))";
        rewriteDeclStr << "asm(\"CoVer_Wrapper_" + mangledName + "\")";
        rewriteDeclStr << ";\n";
        R.InsertTextBefore(decl->getBeginLoc(), rewriteDeclStr.str());

        // Insert modified function body with forward call
        std::string fullFunctionBody = "{\n" +
                                       functionBodiesPre[decl] +
                                       (decl->getReturnType()->isVoidType() ? "    " + buildForwardingCall(decl, CI->getASTContext()) + "\n" :
                                                                              "    auto _ret = " + buildForwardingCall(decl, CI->getASTContext()) + "\n") +
                                       functionBodiesPost[decl] +
                                       (decl->getReturnType()->isVoidType() ? "" : "    return _ret;\n") +
                                       "}";
        R.InsertTextAfter(LOC_PRIOR_SEMI(CI, SM, decl), fullFunctionBody);
    }

    // The main file buffer is output, so splice in the rewritten included contract files.
    // Placed after the original main file content, but before the generated main and memory functions
    std::string contractCopies;
    for (FileID FID : ContractFiles) {
        raw_string_ostream os(contractCopies);
        os << "\n// Converted contracts of " << SM.getFileEntryRefForID(FID)->getName() << "\n";
        R.getEditBuffer(FID).write(os);
    }
    R.InsertTextBefore(SM.getLocForEndOfFile(SM.getMainFileID()), contractCopies);

    // Copy in the report function and output utility headers
    std::error_code EC;
    const char rangeSet[] = {
        #embed "../Templates/RangeSet.hpp"
        , '\0'
    };
    const char callsiteUtil[] = {
        #embed "../Templates/Callsites.hpp"
        , '\0'
    };
    const char reportUtil[] = {
        #embed "../Templates/ContractReport.hpp"
        , '\0'
    };
    const std::pair<std::string, const char *> templates[] = {
        {"RangeSet.hpp",       rangeSet},
        {"Callsites.hpp",      callsiteUtil},
        {"ContractReport.hpp", reportUtil},
    };
    for (auto &[name, data] : templates) {
        std::error_code EC;
        raw_fd_ostream outfile(output_path + "/" + name, EC, sys::fs::OF_Text);
        outfile << data << "\n";
        R.InsertTextBefore(SM.getLocForStartOfFile(SM.getMainFileID()), "#include \"" + name + "\"\n");
    }

    const char reportFunc[] = {
        #embed "../Templates/ReportFunc.cpp"
        , '\0'
    };
    R.InsertTextAfter(SM.getLocForEndOfFile(SM.getMainFileID()), reportFunc);

    // Uses the output helpers of the report function, so it has to follow it
    const char coverageFunc[] = {
        #embed "../Templates/Coverage.cpp"
        , '\0'
    };
    R.InsertTextAfter(SM.getLocForEndOfFile(SM.getMainFileID()), coverageFunc);
    R.InsertTextAfter(SM.getLocForEndOfFile(SM.getMainFileID()), createCoverageRefsStr());

    // Perform output for include file
    FileID FID = SM.getMainFileID();
    raw_fd_ostream Out(output_path + "/include.cpp", EC, sys::fs::OF_Text);
    R.getEditBuffer(FID).write(Out);
}

}

FunctionDecl* createMemDummy(std::string name, ASTContext& Ctx) {
    static QualType memFTy = Ctx.getFunctionType(Ctx.VoidTy, {Ctx.getUIntPtrType()}, FunctionProtoType::ExtProtoInfo());
    FunctionDecl* F = FunctionDecl::Create(Ctx, Ctx.getTranslationUnitDecl(), {}, {}, &Ctx.Idents.get(name), memFTy, Ctx.getTrivialTypeSourceInfo(memFTy), SC_Static);
    F->addAttr(AsmLabelAttr::CreateImplicit(Ctx, name));

    ParmVarDecl* param = ParmVarDecl::Create(Ctx, F, {}, {}, &Ctx.Idents.get("ptr"), Ctx.getUIntPtrType(), Ctx.getTrivialTypeSourceInfo(Ctx.getUIntPtrType()), SC_None, nullptr);
    F->setParams({param});
    return F;
}

export namespace ContractConverter {
    void Convert(ContractInfo DB, CompilerInstance& _CI, std::string output_path, std::optional<std::set<std::string>> const& used_funcs, std::optional<std::string> const& coverage_refs) {
        CI = &_CI;
        UsedFuncs = used_funcs;
        CoverageRefs = coverage_refs;
        ContractFiles = DB.ContractFiles;
        memRF = createMemDummy("CoVer_MemRDummy", CI->getASTContext());
        memWF = createMemDummy("CoVer_MemWDummy", CI->getASTContext());
        for (auto& [Decl, Data] : DB.Contracts) {
            errs() << "Converting contract for " << Decl->getDeclName() << "\n";
            if (Data.Pre) {
                DeclToPreConds[Decl] = constructFormula(Data.Pre, ConstructMode::PRE, Decl, DB);
            }
            if (Data.Post) {
                if (isUsed(Decl)) PostCallChecks += constructFormula(Data.Post, ConstructMode::POSTCALL, Decl, DB) + " && ";
                std::string newRel = constructFormula(Data.Post, ConstructMode::RELEASE, Decl, DB);
                if (ReleaseChecks.contains(Decl)) ReleaseChecks[Decl].relStr = newRel; // Avoid adding useless conditions if decl did not contain relops
            }
        }
        if (!PostCallChecks.empty()) PostCallChecks.erase(PostCallChecks.size() - 4); // Remove trailing " && "
        performOutput(output_path);
    }
}
