#pragma once

#include "BaseAnalysis.h"
#include "DynamicAnalysis.h"
#include <string>
#include <vector>

struct ReleaseAnalysis : BaseAnalysis<ReleaseAnalysis> {
    public:
        ReleaseAnalysis(void const* func_supplier, ReleaseOp_t* rOP);
        ANALYSIS_PREAMBLE Fulfillment functionPreCBImpl(void* const& func, CallsiteInfo const& callsite);
        ANALYSIS_PREAMBLE Fulfillment functionPostCBImpl(void* const& func, CallsiteInfo const& callsite) { return Fulfillment::UNKNOWN; };
        ANALYSIS_PREAMBLE Fulfillment memoryCBImpl(CodePtr const& location, void const* const& memory, bool const& isWrite);
        ANALYSIS_PREAMBLE Fulfillment exitCBImpl(CodePtr const& location) const { return supplierSeen ? Fulfillment::FULFILLED : Fulfillment::INACTIVE; };

        CallBacks requiredCallbacksImpl() const;

        // Forbidden buffers currently tracked across all instances, indexed by isWrite
        static inline std::size_t pendingForbMem[2] = {0, 0};

        // Called once this analysis is no longer in its memory callback list.
        // Stops its buffers from holding the hooks on the slow path.
        void leftMemList() {
            if (!countsPending) return;
            pendingForbMem[forbIsWrite] -= forbMem.size();
            countsPending = false;
        }

    private:
        void adjustPending(std::ptrdiff_t delta) { if (countsPending) pendingForbMem[forbIsWrite] += delta; }
        bool countsPending = true;

        // Configuration
        void const* func_supplier;
        bool forbIsRW = false;
        bool forbIsWrite = false;
        ParamAccess rwAcc;
        int32_t rwIdx;
        void const* forbiddenOp;
        std::string target_str_forb; // Either tag str or func str
        std::vector<void const*> forb_funcs;
        std::vector<CallParam_t*> params_forb;
        std::string target_str_rel; // Either tag str or func str
        std::vector<void const*> rel_funcs;
        std::vector<CallParam_t*> params_release; // Required parameters

        // Analysis temporaries
        std::vector<CallsiteInfo> forbiddenCallsites;
        std::vector<ConcreteParam> forbMem;
        bool supplierSeen = false; // Without a supplier call, there is nothing to decide at exit
};
