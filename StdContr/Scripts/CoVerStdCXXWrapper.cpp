#include <llvm/Support/CommandLine.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/WithColor.h>

import std;

using namespace llvm;

// Create a category to group wrapper specific options in the help output
static cl::OptionCategory WrapperCategory("CoVerStdCXX compile wrapper options");

static cl::opt<bool> ExecDryRun("dry-run",
    cl::desc("Only show the commands that would be run, but do not perform any. Implies --verbose"),
    cl::cat(WrapperCategory));

static cl::opt<bool> ExecVerbose("verbose",
    cl::desc("Print commands to be executed"),
    cl::cat(WrapperCategory));

static cl::opt<std::string> ClangPath("wrap-target-clang",
    cl::desc("Set the clang++ compiler (for the frontend plugin)"),
    cl::value_desc("clang compiler path"),
    cl::init("clang++"),
    cl::cat(WrapperCategory));

static cl::opt<std::string> GCCPath("wrap-target-gcc",
    cl::desc("Set the g++ compiler (for the compilation + backend plugin)"),
    cl::value_desc("g++ compiler path"),
    cl::init("g++"),
    cl::cat(WrapperCategory));

static cl::list<std::string> ContractFiles("contract-file",
    cl::desc("Path to a header with CoVer contracts to convert"),
    cl::CommaSeparated,
    cl::cat(WrapperCategory));

static cl::opt<std::string> CoverageReport("coverage-report",
    cl::desc("Static analysis report for coverage check"),
    cl::value_desc("JSON report path"),
    cl::cat(WrapperCategory));

static cl::opt<bool> InstrumentFiltered("instrument-filtered",
    cl::desc("Only instrument memory accesses on locations of the static analysis report (requires --coverage-report)"),
    cl::cat(WrapperCategory));

static cl::opt<std::string> TempPath("temp-path",
    cl::desc("Set where to store temporary files (source with converted contracts/wrappers, backend wrapfile)"),
    cl::init("/tmp/CoVerStdCXX"),
    cl::cat(WrapperCategory));

static cl::list<std::string> CompilerParams(cl::Sink,
    cl::desc("<compiler params>"));

static cl::opt<std::string> Autocomplete("autocomplete",
    cl::desc("Provide autocompletion for shell"),
    cl::Hidden);

std::string_view constexpr common_flags = " -g -std=c++26 -fcontracts -I\"@CONTR_INCLUDE_PATH@\" ";

std::regex const source_file_ending(".*(\\.cpp|\\.cc|\\.cxx|\\.c)$");
std::regex const link_file_ending(".*(\\.a|\\.so)");
std::regex const obj_file_ending(".*(\\.o|\\.ll)");

std::vector<std::string> source_files;
std::string bitcode_files;
std::string dest_arg;
std::string opt_level;
std::string stop_flag;
std::string preproc_args; // Also needed by the frontend, e.g. for the includes of the contract header
bool isLinking = true;

// Files kept in the temp path between invocations of one build
std::string markerFile() { return TempPath + "/frontend_done"; }       // Frontend has run, wrapfile exists
std::string usedListFile() { return TempPath + "/cover_used_funcs"; }  // Functions the program references
std::string flagsFile() { return TempPath + "/cover_compile_flags"; }  // Compile flags to build the wrappers with, then preprocessor flags for the frontend
std::string contractsFile() { return TempPath + "/cover_contracts.h"; } // Includes all contract files, input for the frontend
std::string coverageRefsFile() { return TempPath + "/cover_coverage_refs"; } // Relevant locations of the static analysis report

void removeTemporaries() {
    std::filesystem::remove(markerFile());
    std::filesystem::remove(usedListFile());
    std::filesystem::remove(flagsFile());
    std::filesystem::remove(contractsFile());
    std::filesystem::remove(coverageRefsFile());
}

// Write the header including all contract files. Written to a unique file and renamed,
// so parallel invocations never see a partially written header
void writeContractsFile() {
    if (ExecDryRun) return;
    std::filesystem::create_directories(TempPath.getValue());
    std::string const tmp = contractsFile() + "." + std::to_string(std::random_device{}());
    {
        std::ofstream out(tmp);
        for (std::string const& file : ContractFiles)
            out << "#include \"" << std::filesystem::absolute(file).lexically_normal().string() << "\"\n";
    }
    std::filesystem::rename(tmp, contractsFile());
}

// Absolute, normalized, and with symlinks resolved as far as the path exists. The backend does the same
// with the file names it compiles, so sources reached through different symlinks still match.
std::string canonicalFile(std::string const& file) {
    std::error_code ec;
    std::filesystem::path const absolute = std::filesystem::absolute(file, ec);
    std::filesystem::path const canonical = std::filesystem::weakly_canonical(absolute, ec);
    return (ec ? absolute.lexically_normal() : canonical).string();
}

// Preprocess the static analysis report into lines of "file\tline\ttype" for the plugins, one per reference.
// Written to a unique file and renamed, as with the contracts file. Only warns if warn is set, to not
// repeat the warning for every unit of a build
void writeCoverageRefsFile(bool warn) {
    if (ExecDryRun) return;
    ErrorOr<std::unique_ptr<MemoryBuffer>> buffer = MemoryBuffer::getFile(CoverageReport.getValue());
    if (!buffer) {
        errs() << "Could not open static analysis report " << CoverageReport << ": " << buffer.getError().message() << "\n";
        exit(EXIT_FAILURE);
    }
    Expected<json::Value> report = json::parse((*buffer)->getBuffer());
    // A report without any findings has null messages
    json::Value const* messages_v = report && report->getAsObject() ? report->getAsObject()->get("messages") : nullptr;
    json::Array const* messages = messages_v ? messages_v->getAsArray() : nullptr;
    if (!messages_v || (!messages && messages_v->kind() != json::Value::Null)) {
        errs() << "Static analysis report " << CoverageReport << " is of invalid format!\n";
        if (!report) consumeError(report.takeError());
        exit(EXIT_FAILURE);
    }

    std::set<std::string> lines;
    std::set<std::string> missing; // Referenced files not on disk, e.g. the report was generated from other sources
    for (json::Value const& msg_v : messages ? *messages : json::Array()) {
        json::Object const* msg = msg_v.getAsObject();
        if (!msg) continue;
        // As the LLVM based coverage check reports the type, but not every message has one
        std::string type = msg->getString("type").value_or("").str();
        if (type.empty()) type = msg->getString("error_id").value_or("").str();
        if (type.empty()) type = "unknown";
        json::Array const* refs = msg->getArray("references");
        if (!refs) continue;
        for (json::Value const& ref_v : *refs) {
            json::Object const* ref = ref_v.getAsObject();
            if (!ref) continue;
            std::string const file = ref->getString("file").value_or("").str();
            std::int64_t const line = ref->getInteger("line").value_or(0);
            if (file.empty() || file == "UNKNOWN" || line <= 0) continue; // No debug location, cannot be checked
            std::string const canonical = canonicalFile(file);
            if (!std::filesystem::exists(canonical)) missing.insert(canonical);
            lines.insert(canonical + "\t" + std::to_string(line) + "\t" + type);
        }
    }

    if (warn && !missing.empty()) {
        WithColor::warning() << missing.size() << " file(s) referenced by the static analysis report " << CoverageReport
                             << " do not exist, e.g. " << *missing.begin() << "\n"
                             << "Their locations are never marked as reached, so the coverage check reports them as not checked"
                             << (InstrumentFiltered ? ", and no memory accesses are instrumented for them" : "") << ".\n"
                             << "Generate the report from the same source files as this build.\n";
    }

    std::filesystem::create_directories(TempPath.getValue());
    std::string const tmp = coverageRefsFile() + "." + std::to_string(std::random_device{}());
    {
        std::ofstream out(tmp);
        for (std::string const& line : lines) out << line << "\n";
    }
    std::filesystem::rename(tmp, coverageRefsFile());
}

std::string exec(std::string const& cmd, bool interactive = true) {
    int rc;
    std::string res;
    if (interactive) {
        int status = std::system(cmd.c_str());
        rc = (status != -1 && WIFEXITED(status)) ? WEXITSTATUS(status) : EXIT_FAILURE;
        res = "";
    } else {
        std::array<char, 128> buffer;
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) {
            throw std::runtime_error("popen() failed!");
        }
        while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
            res += buffer.data();
        }
        rc = WEXITSTATUS(pclose(pipe));
    }
    if (rc != 0) {
        // Cleanup before aborting
        removeTemporaries();
        exit(rc);
    }
    return res;
}

void execSafe(std::string const& cmd) {
    if (ExecVerbose || ExecDryRun)
        std::cout << "Wrapper " << (ExecDryRun ? "would execute: " : "is executing: ") << cmd << "\n";
    if (!ExecDryRun) exec(cmd);
}

std::string getOptParam(std::string param, std::string full) {
    if (full.starts_with(param + "=")) {
        return full.substr((param + "=").size(), std::string::npos);
    }
    return "";
}

// Allowed forwarded flags for both clang and GCC, here: preproc flags
constexpr std::array preproc_flags = std::to_array<std::string_view>({"-I", "-D", "-U", "-isystem", "-iquote", "-idirafter", "-include"});

std::pair<std::string,std::string> parseCompilerParams(std::vector<std::string> const& all_args) {
    std::string rem_args_link;
    std::string rem_args_compile;

    for (int i = 0; i < all_args.size(); i++) {
        std::string arg = all_args[i];
        bool const isPreprocFlag = std::ranges::any_of(preproc_flags, [&](std::string_view flag) { return arg.starts_with(flag); });
        if (isPreprocFlag) {
            bool const separateValue = std::ranges::contains(preproc_flags, arg) && i + 1 < all_args.size();
            if (separateValue) arg += " " + all_args[++i];
            preproc_args += " " + arg;
            rem_args_link += " " + arg;
            rem_args_compile += " " + arg;
        } else if (std::regex_match(arg, source_file_ending)) {
            source_files.push_back(arg);
        } else if (arg == "-o") {
            dest_arg = " " + arg + " " + all_args[++i];
        } else if (arg == "-c" || arg == "-E") {
            isLinking = false;
            stop_flag = " " + arg;
        } else if (std::regex_match(arg, link_file_ending)) {
            rem_args_link += " " + arg;
        } else if (std::regex_match(arg, obj_file_ending)) {
            bitcode_files += " " + arg;
        } else if (arg == "-MT") {
            rem_args_compile += " " + arg + " " + all_args[++i];
        } else if (arg.starts_with("-O")) {
            opt_level = " " + arg;
        } else {
            rem_args_link += " " + arg;
            rem_args_compile += " " + arg;
        }
    }

    return {rem_args_link, rem_args_compile};
}

int main(int argc, const char** argv) {
    cl::HideUnrelatedOptions(WrapperCategory);
    cl::ParseCommandLineOptions(argc, argv,
        "CoVerStdCXX - Compiler Wrapper which uses C++26 contracts to verify CoVer contracts\n");

    if (argc <= 1) {
        cl::PrintHelpMessage();
        exit(0);
    }

    // Provide --autocomplete command for bash-completion
    if (Autocomplete.getNumOccurrences() > 0) {
        StringRef Input = Autocomplete;

        // Split by comma
        SmallVector<StringRef, 4> args;
        Input.split(args, ',');
        if (args.empty()) return 0;
        StringRef Prefix = args.back();

        if (!Prefix.starts_with('-')) return 0; // Default to File input

        // Strip the leading dashes from the bash input
        Prefix = Prefix.ltrim('-');
        for (auto &It : cl::getRegisteredOptions()) {
            StringRef OptName = It.getFirst();
            if (It.getSecond()->getOptionHiddenFlag() != cl::NotHidden) continue;
            if (OptName.starts_with(Prefix)) {
                outs() << "--" << OptName << "\n";
            }
        }
        return 0;
    }

    if (ContractFiles.empty()) {
        errs() << "No contract header file(s) specified! Aborting\n";
        return 1;
    }

    std::string rem_link, rem_compile;
    std::tie(rem_link, rem_compile) = parseCompilerParams(CompilerParams);

    // The frontend runs on a header including all contract files, and has to be told which files those are
    // Coverage check against the static analysis report, if one was given
    std::string frontendCoverageArg, backendCoverageArg;
    if (InstrumentFiltered && CoverageReport.empty()) {
        errs() << "--instrument-filtered requires a static analysis report given using --coverage-report! Aborting\n";
        return 1;
    }
    if (!CoverageReport.empty()) {
        // Warn once per build: When linking, or on the first invocation, which runs the frontend
        writeCoverageRefsFile(isLinking || !std::filesystem::exists(markerFile()));
        frontendCoverageArg = " -fplugin-arg-CoVerStdCXXFrontend-coverage-refs=\"" + coverageRefsFile() + "\"";
        backendCoverageArg = " -fplugin-arg-CoVerStdCXXBackend-coverage-refs=\"" + coverageRefsFile() + "\"";
        if (InstrumentFiltered) backendCoverageArg += " -fplugin-arg-CoVerStdCXXBackend-filter-memory";
    }

    auto const frontendCmd = [&](std::string const& frontendFlags) {
        writeContractsFile();
        std::string cmd = ClangPath + " -fsyntax-only -I\"@CONTR_INCLUDE_PATH@\"" + frontendFlags + " "
                          + "-fplugin=@COVER_STDCXX_FRONTEND_PATH@ "
                          + "-fplugin-arg-CoVerStdCXXFrontend-output-folder=\"" + TempPath + "\"" + frontendCoverageArg + " ";
        for (std::string const& file : ContractFiles)
            cmd += "-fplugin-arg-CoVerStdCXXFrontend-contract-file=\"" + std::filesystem::absolute(file).lexically_normal().string() + "\" ";
        return cmd + "-g -x c++-header \"" + contractsFile() + "\"";
    };

    if (!std::filesystem::exists(markerFile())) {
        // Run frontend pass on input header, generating the wrapfile for the backend
        execSafe(frontendCmd(preproc_args));

        // List of referenced functions, filled by the backend for each unit. Not truncated, as parallel
        // first invocations may race here. A stale list only adds wrappers, it is removed after linking.
        if (!ExecDryRun) {
            std::ofstream{usedListFile(), std::ios::app};
            std::ofstream(flagsFile()) << rem_compile << opt_level << "\n" << preproc_args;
            std::ofstream{markerFile()};
        }
    }

    std::string GCCPluginLoad = " -g -fplugin=@COVER_STDCXX_BACKEND_PATH@ -fplugin-arg-CoVerStdCXXBackend-list=" + TempPath + "/cover_wrapfile "
                              + "-fplugin-arg-CoVerStdCXXBackend-used-list=" + usedListFile() + backendCoverageArg + " ";

    if (!isLinking) {
        std::string sources;
        for (std::string const& src : source_files) sources += " " + src;
        execSafe(GCCPath + GCCPluginLoad + rem_compile + opt_level + common_flags + stop_flag + sources + dest_arg);
        return 0;
    }

    // Compile sources on their own first, so their used functions are known before generating the wrappers
    std::string objects = bitcode_files;
    std::vector<std::string> source_objects;
    for (std::string const& src : source_files) {
        std::string obj = TempPath + "/cover_src_" + std::to_string(source_objects.size()) + ".o";
        execSafe(GCCPath + GCCPluginLoad + rem_compile + opt_level + common_flags + " -c " + src + " -o " + obj);
        source_objects.push_back(obj);
        objects += " " + obj;
    }

    // Generate wrappers only for the functions the program calls, then compile them
    // with the flags of the first invocation, as those can find the contract header's includes
    std::string wrapper_flags = rem_compile + opt_level;
    std::string frontend_flags = preproc_args;
    if (std::ifstream in(flagsFile()); in) {
        std::getline(in, wrapper_flags);
        std::getline(in, frontend_flags);
    }
    execSafe(frontendCmd(frontend_flags) + " -fplugin-arg-CoVerStdCXXFrontend-used-list=" + usedListFile());
    execSafe(GCCPath + " " + wrapper_flags + " -fplugin=@COVER_STDCXX_BACKEND_PATH@ -fplugin-arg-CoVerStdCXXBackend-runtime -c" + common_flags + TempPath + "/include.cpp -o " + TempPath + "/include.o");

    // Finish normal compilation process.
    // include.o has to stay behind the objects here!
    execSafe(GCCPath + rem_link + opt_level + common_flags + objects + dest_arg + " " + TempPath + "/include.o -Wl,--whole-archive @COVER_INTRINSICS_LIB_PATH@ -Wl,--no-whole-archive -lstdc++");

    // Delete old temporaries at end
    for (std::string const& obj : source_objects) std::filesystem::remove(obj);
    removeTemporaries();
}
