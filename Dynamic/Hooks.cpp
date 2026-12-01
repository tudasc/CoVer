#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <cstdarg>

#include <ffi.h>

#include "DynamicAnalysis.h"
#include "DynamicUtils.h"

#include "Hooks.hpp"

// Provided by the annotation verifier, if the program has annotations
extern "C" __attribute__((weak)) void CoVer_AnnotDiscardCoverage();

extern "C" void __attribute__((visibility("default"))) PPDCV_Initialize(int32_t* argc, char*** argv, ContractDB_t const* DB) {
    DynamicUtils::createMessage("Initializing...");
    DynamicUtils::Initialize(DB);

    if (*argc >= 2) {
        std::string arg = (*argv)[1];
        if (arg == "--cover:check-coverage") {
            DynamicUtils::createMessage("Coverage check requested!");
            // The program is not executed, so its annotations are not visited either
            if (CoVer_AnnotDiscardCoverage) CoVer_AnnotDiscardCoverage();
            // Fill relevant locs
            std::unordered_set<Reference_t*> relevantLocs;
            for (int i = 0; i < DB->num_references; i++)
                relevantLocs.insert(&DB->references[i]);
            std::vector<std::pair<std::string, void*>> coverageVisited;
            std::error_code ec;
            for (std::filesystem::path const& entry : std::filesystem::directory_iterator(coverage_prefix, ec)) {
                if (entry.filename().string().starts_with("CoVerCoverage")) {
                    DynamicUtils::out() << "Reading coverage file " << entry.filename() << "...\n";
                    std::ifstream coverage_file(entry);
                    std::string line = "";
                    while (std::getline(coverage_file, line)) {
                        if (line.empty()) continue;
                        int pos = line.find_first_of('|');
                        std::string parsed_loc_s = line.substr(pos + 1);
                        long parsed_loc = std::strtoul(parsed_loc_s.c_str(), nullptr, 16);
                        coverageVisited.push_back({line.substr(0, pos), (void*)parsed_loc});
                    }
                }
            }
            if (!coverageVisited.empty()) DynamicUtils::out() << "Coverage read complete, no more coverage files detected. Checking...\n";
            else DynamicUtils::out() << "No coverage data found. Either program was not executed, or no relevant locations were encountered.\n";
            for (std::pair<std::string,void const*> loc : coverageVisited) {
                std::string locstr = DynamicUtils::getFileRefStr(loc.first, loc.second);
                std::erase_if(relevantLocs, [&](Reference_t* relRef){ return relRef->ref == locstr; });
            }
            if (!relevantLocs.empty()) {
                DynamicUtils::out() << "Coverage error detected!\n";
                std::unordered_set<std::string> reportedLocs;
                for (Reference_t* const& unvisited : relevantLocs) {
                    if (reportedLocs.contains(std::string(unvisited->ref) + unvisited->type)) continue;
                    reportedLocs.insert(std::string(unvisited->ref) + unvisited->type);
                    DynamicUtils::out() << "Relevant location " << unvisited->ref << " of error \"" << unvisited->type << "\" not checked!\n";
                }
                exit(EXIT_FAILURE);
            } else {
                DynamicUtils::out() << "No coverage errors found.\n";
                exit(0);
            }
        }
    }

    visitedLocs.reserve(DB->num_references * 3); // Reserve more as some lines contain multiple callbacks

    // Create contract map and analyses for each operation
    for (int i = 0; i < DB->num_contracts; i++) {
        void* function = DB->contracts[i].function;
        if (!contrs.contains(function)) contrs[function] = {};
        contrs[function].push_back(DB->contracts[i]);
        if (DB->contracts[i].precondition) {
            recurseCreateAnalyses(DB->contracts[i].precondition, nullptr, true, function);
            toplevel_to_contract[DB->contracts[i].precondition] = &DB->contracts[i];
        }
        if (DB->contracts[i].postcondition) {
            recurseCreateAnalyses(DB->contracts[i].postcondition, nullptr, false, function);
            toplevel_to_contract[DB->contracts[i].postcondition] = &DB->contracts[i];
        }
    }

    DynamicUtils::out() << "Registered " << all_analyses.size() << " analyses\n";

    contract_status.reserve(formula_parents.size() + 2);

    atexit(PPDCV_destructor);

    DynamicUtils::createMessage("Finished Initializing!");
}

ffi_type* getFFIType(int32_t size, bool isFloat) {
    switch (size) {
        case 0: return &ffi_type_void;
        case 16: return &ffi_type_uint16;
        case 32: return isFloat ? &ffi_type_float : &ffi_type_uint32;
        default: return isFloat ? &ffi_type_double : &ffi_type_pointer;
    }
}

struct cifCache {
    void* func;
    std::vector<ffi_type*> arg_types;
    ffi_cif cif;
};
static std::vector<cifCache> cached_cifs;

extern "C" void* __attribute__((visibility("default"))) PPDCV_FunctionCallback(bool isRef, void* function, int32_t ret_size, int32_t num_params, ...) {
    CallsiteInfo callsite = { .location = __builtin_return_address(0) };
    callsite.params.reserve(num_params);
    std::va_list list;
    static std::vector<ffi_type*> ffi_arg_types;
    static std::vector<void*> ffi_arg_values_ptr;
    static std::vector<void*> ffi_arg_values_store;

    cifCache cif_c = {nullptr};
    for (cifCache& entry : cached_cifs) {
        if (function == entry.func) {
            cif_c = entry;
            break;
        }
    }
    ffi_arg_values_store.reserve(num_params);
    ffi_arg_values_store.clear();
    ffi_arg_values_ptr.reserve(num_params);
    ffi_arg_values_ptr.clear();
    if (!cif_c.func) {
        cif_c.arg_types.reserve(num_params);
    }

    va_start(list, num_params);
    for (int i = 0; i < num_params; i++) {
        uint32_t param_size = va_arg(list,uint32_t);
        void* param_val = va_arg(list,void*);
        if (param_size >> 16 & 0b100) {
            // This is an undefined value. The program must be buggy af
            // LLVM is sometimes funny and chooses valid ptrs for undef. Need to undermine this.
            param_val = (void*)0xDEADBEEF;
        }
        if ((param_size >> 16) & 0b1) {
            // Need to deref value first
            callsite.params.push_back({*(void**)param_val, param_size & 0xFF});   
        } else {
            callsite.params.push_back({param_val, param_size & 0xFF});
        }
        if (!cif_c.func) {
            cif_c.arg_types.push_back(getFFIType((param_size >> 8) & 0xFF, (param_size >> 16) & 0b10));
        }
        ffi_arg_values_store.push_back(param_val);
        ffi_arg_values_ptr.push_back(&ffi_arg_values_store[i]);
    }
    va_end(list);

    // Run event handlers and remove analysis if done
    HANDLE_CALLBACK(analyses_with_funcPreCB, onFunctionCallPre, function, callsite);

    // Call the intercepted function
    if (!cif_c.func) {
        cif_c.func = function;
        ffi_prep_cif(&cif_c.cif, FFI_DEFAULT_ABI, num_params, getFFIType(ret_size & 0xFFFF, (ret_size >> 16) & 0b10), cif_c.arg_types.data());
        cached_cifs.push_back(cif_c);
    }
    cif_c.cif.arg_types = cif_c.arg_types.data(); // Might have been moved, need to keep updated here.
    void* res = nullptr;
    ffi_call(&cif_c.cif, FFI_FN(function), &res, ffi_arg_values_ptr.data());

    // Run event handlers again for the postCBs, including the newly returned value
    callsite.retval = res;
    HANDLE_CALLBACK(analyses_with_funcPostCB, onFunctionCallPost, function, callsite);

    return res;
}

// Kept out of line so the hooks below stay leaf functions without a prologue
template<bool isWrite>
[[gnu::noinline]] static void memCallbackSlow(bool isRef, void const* buf, void const* caller) {
    if (isWrite) HANDLE_CALLBACK_AT(caller, analyses_with_memWCB, onMemoryAccess, buf, true)
    else HANDLE_CALLBACK_AT(caller, analyses_with_memRCB, onMemoryAccess, buf, false)
}

template<bool isWrite>
[[gnu::always_inline]] static inline void memCallback(bool isRef, void const* buf, void const* caller) {
    // No forbidden buffer pending: no analysis can react to the access, only coverage needs recording
    if (ReleaseAnalysis::pendingForbMem[isWrite] == 0) [[likely]] {
        if (isRef) [[unlikely]] visitedLocs.insert(caller);
        return;
    }
    memCallbackSlow<isWrite>(isRef, buf, caller);
}

extern "C" void __attribute__((visibility("default"))) PPDCV_MemRCallback(bool isRef, void const* buf) {
    memCallback<false>(isRef, buf, __builtin_return_address(0));
}
extern "C" void __attribute__((visibility("default"))) PPDCV_MemWCallback(bool isRef, void const* buf) {
    memCallback<true>(isRef, buf, __builtin_return_address(0));
}
