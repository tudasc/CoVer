#include <clang/AST/ASTConsumer.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendPluginRegistry.h>

import std;
import ContractCollector;
import ContractValueCollector;
import ContractConverter;
import ContractInfo;

using namespace clang;
using namespace llvm;

class ContractConsumer : public ASTConsumer {
  public:
    explicit ContractConsumer(CompilerInstance& _CI, std::string _output_folder, std::optional<std::set<std::string>> const& _used_funcs, std::vector<std::string> const& _contract_files, std::optional<std::string> const& _coverage_refs)
        : CI(_CI), output_path(_output_folder), used_funcs(_used_funcs), contract_files(_contract_files), coverage_refs(_coverage_refs) {}

    void HandleTranslationUnit(ASTContext& Ctx) override {
        errs() << "Started CoVerStdCXXConverter\n";

        // Parsed result holder
        ContractInfo info;

        // The main file only includes the given contract files
        SourceManager& SM = Ctx.getSourceManager();
        for (std::string const& path : contract_files)
            info.ContractFiles.insert(SM.translateFile(*CI.getFileManager().getOptionalFileRef(path)));

        // Get contracts from the func annots
        ContractCollector::FuncDeclVisitor FuncVisitor(Ctx, info);
        FuncVisitor.TraverseDecl(Ctx.getTranslationUnitDecl());

        // Get the values from the global contract values
        ContractValueCollector::VarDeclVisitor VarVisitor(Ctx, info);
        VarVisitor.TraverseDecl(Ctx.getTranslationUnitDecl());

        llvm::outs() << "-- " << info.Contracts.size() << " CoVer contract(s) encountered\n";
        ContractConverter::Convert(info, CI, output_path, used_funcs, coverage_refs);
    }

  private:
    CompilerInstance& CI;
    std::string output_path;
    std::optional<std::set<std::string>> const& used_funcs;
    std::vector<std::string> const& contract_files;
    std::optional<std::string> const& coverage_refs;
};

class CoVerStdCXXFrontend : public PluginASTAction {
  public:
    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance& CI, llvm::StringRef) override {
        return std::make_unique<ContractConsumer>(CI, output_path, used_funcs, contract_files, coverage_refs);
    }

    bool ParseArgs(const CompilerInstance& CI, const std::vector<std::string>& Args) override {
        if (!Args.empty()) {
            for (int i = 0; i < Args.size(); i++) {
                constexpr std::string_view OUTPUT_ARG = "output-folder=";
                constexpr std::string_view USED_ARG = "used-list=";
                constexpr std::string_view CONTRACT_ARG = "contract-file=";
                constexpr std::string_view COVERAGE_ARG = "coverage-refs=";
                if (Args[i].starts_with(OUTPUT_ARG)) {
                    output_path = Args[i].substr(OUTPUT_ARG.size());
                    if (output_path.empty()) {
                        errs() << "No output folder specified!\n";
                        return false;
                    }
                } else if (Args[i].starts_with(USED_ARG)) {
                    // Only emit wrappers for functions actually called by the user
                    used_funcs.emplace();
                    std::ifstream in(Args[i].substr(USED_ARG.size()));
                    for (std::string line; std::getline(in, line);)
                        if (!line.empty()) used_funcs->insert(line);
                } else if (Args[i].starts_with(CONTRACT_ARG)) {
                    // Contract file included by the main file, may be given multiple times
                    contract_files.push_back(Args[i].substr(CONTRACT_ARG.size()));
                } else if (Args[i].starts_with(COVERAGE_ARG)) {
                    // Relevant locations of the static analysis report, for the coverage check
                    coverage_refs = Args[i].substr(COVERAGE_ARG.size());
                } else {
                    errs() << "Unrecognized option " << Args[i] << "!\n";
                    return false;
                }
            }
        }
        return true;
    }

    /// Run alongside the normal compilation instead of replacing it.
    PluginASTAction::ActionType getActionType() override { return ReplaceAction; }

  private:
    std::string output_path;
    std::optional<std::set<std::string>> used_funcs;
    std::vector<std::string> contract_files;
    std::optional<std::string> coverage_refs;
};

static FrontendPluginRegistry::Add<CoVerStdCXXFrontend> X("CoVerStdCXXFrontend", "Transform CoVer to C++26 contracts, and generate wrapper files as necessary");
