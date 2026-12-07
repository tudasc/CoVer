#include "ContractManager.hpp"

#include "ContractTree.hpp"

import std;
import LLVMModule;
import ContractDataExtractor;
import ContractPassUtility;
import ContractMatching;
import InteractiveUI;
import InteractiveUtils;

using namespace llvm;

static cl::opt<bool> ClMultiReports(
    "cover-allow-multireports", cl::init(false),
    cl::desc("Allow multiple error reports of the same contract"),
    cl::Hidden);
static cl::opt<InteractiveUI::InteractMode> ClInteractMode(
    "cover-interact-mode", cl::init(InteractiveUI::InteractMode::NONE),
    cl::desc("Interactive mode frontend"),
    cl::values(
        cl::OptionEnumValue{"none", int(InteractiveUI::InteractMode::NONE), "Not interactive"},
        cl::OptionEnumValue{"tui", int(InteractiveUI::InteractMode::TUI), "Terminal UI"},
        cl::OptionEnumValue{"gui", int(InteractiveUI::InteractMode::GUI), "Graphical UI"}),
    cl::Hidden);
static cl::opt<bool> ClIROutput(
    "cover-ir-output", cl::init(false),
    cl::desc("Print IR instead of human-readable output"),
    cl::Hidden);
static cl::opt<std::string> ClKeepIR(
    "cover-keep-ir", cl::init(""),
    cl::desc("Keep IR (after determinization)"),
    cl::Hidden);

static std::optional<std::string> getFuncName(CallBase* FuncCall) {
    if (!FuncCall->getCalledFunction()) {
        if (!FuncCall->getCalledOperand()->getName().empty()) {
            return FuncCall->getCalledOperand()->getName().data();
        } else {
            return std::nullopt;
        }
    }
    return FuncCall->getCalledFunction()->getName().data();
}

ContractManagerAnalysis::ContractDatabase ContractManagerAnalysis::run(Module &M, ModuleAnalysisManager &AM) {
    curDatabase.start_time = std::chrono::system_clock::now();
    curDatabase.allowMultiReports = ClMultiReports;
    curDatabase.isInteractive = ClInteractMode != InteractiveUI::InteractMode::NONE;

    errs() << "CoVer: Running Contract Manager on Module: " << M.getName() << "\n";
    ContractPassUtility::Initialize(M, AM, ClIROutput);
    ContractMatching::Initialize();

    extractFromAnnotations(M);
    extractFromFunction(M);

    // Annotations done, now add value pairs to database
    for (GlobalVariable& GV : M.globals()) {
        if (GV.getName().contains("ContractValueInfo_")) {
            Constant* data = GV.getInitializer();
            StringRef name =  dyn_cast<ConstantDataArray>(dyn_cast<GlobalVariable>(data->getOperand(0))->getInitializer())->getAsCString();
            Value* val = data->getOperand(1);
            if (ConstantExpr* CE = dyn_cast<ConstantExpr>(data->getOperand(1))) {
                if (isa<IntToPtrInst>(CE->getAsInstruction())) {
                    val = CE->getOperand(0);
                }
            }
            addValueDefinition(name.str(), val);
        }
    }

    double parse_time = std::chrono::duration<double>(std::chrono::system_clock::now() - curDatabase.start_time).count();
    errs() << std::format("CoVer: Parsed contracts after {}s\n", parse_time);

    if (curDatabase.isInteractive && !InteractiveUI::SetMode(ClInteractMode)) curDatabase.isInteractive = false;
    if (curDatabase.isInteractive) {
        InteractiveUI::StartMenu(curDatabase.Contracts, curDatabase.reports, curDatabase.debugHandlers, parse_time);
        if (M.getName() != InteractiveUtils::REANALYSE_FILE) {
            // Write original module
            std::error_code rc;
            llvm::raw_fd_stream orig_file(InteractiveUtils::INTERACT_START_FILE, rc);
            M.print(orig_file, nullptr);
        }
        // Do not count time spent in the start menu for analysis when in interactive mode
        curDatabase.start_time = std::chrono::system_clock::now();
    }

    if (!ClKeepIR.empty()) {
        std::error_code ec;
        raw_fd_ostream outputir(ClKeepIR, ec);
        M.print(outputir, nullptr);
    }

    return curDatabase;
}

void ContractManagerAnalysis::extractFromAnnotations(const Module& M) {
    GlobalVariable* Annotations = M.getGlobalVariable("llvm.global.annotations");
    if (Annotations == nullptr) {
        errs() << "Note: No contract annotations found in Function declarations.\n";
        return;
    }

    Constant* ANNValues = Annotations->getInitializer();

    for (Use& annUse : ANNValues->operands()) {
        ConstantStruct *ANN = dyn_cast<ConstantStruct>(annUse);
        StringRef ANNStr = dyn_cast<ConstantDataArray>(dyn_cast<GlobalVariable>(ANN->getOperand(1))->getInitializer())->getAsCString();
        Function* F =  dyn_cast<Function>(ANN->getOperand(0));
        addContract(ANNStr.str(), F);
    }
}

void ContractManagerAnalysis::extractFromFunction(Module& M) {
    for (Function& F : M) {
        F.removeFnAttr(Attribute::NoInline);
        if (F.getName().starts_with("contract_definitions_fort")) {
            if (F.isDeclaration()) {
                errs() << "Contract definition by function body failed, function body not found!\n";
                continue;
            }
            BasicBlock& BB = F.getEntryBlock(); // Exactly one basic block allowed, so this is ok
            for (Instruction& I : BB) {
                if (CallBase* CB = dyn_cast<CallBase>(&I)) {
                    // Only care about this intrinsic
                    #warning TODO probably should figure out a less hacky way.
                    if (CB->getCalledOperand()->getName() != "llvm.memmove.p0.p0.i64" && CB->getCalledFunction()->getName() != "llvm.memcpy.p0.p0.i64") continue;
                    std::string CallStr = ((ConstantDataArray*)((GlobalVariable*)CB->getArgOperand(1))->getInitializer())->getAsString().str();
                    // Call is from memmove -> insertvalue -> extractvalue -> funccall. on -O0, and memcpy -> funccall on -O1 and above
                    Instruction const* cur = CB->getNextNode();
                    while (cur && !isa<CallBase>(cur)) cur = cur->getNextNode();
                    if (!cur) {
                        errs() << "CRITICAL: Unable to determine a contract definition!\n";
                        continue;
                    }
                    CallBase const* ContrCall = dyn_cast<CallBase>(cur);
                    if (ContrCall->getCalledOperand()->getName() == "declare_contract_") {
                        const Function* ContrSup = (Function*)ContrCall->getArgOperand(0);
                        // Check if this function is actually used in the code apart from the contract definition.
                        // If not, no need to analyse this contract and can safely skip it.
                        if (!ContrSup->getName().starts_with("CoVer_")) {
                            if (ContrSup->hasOneUser()) continue;
                            bool has_callsite = false;
                            for (const User* U : ContrSup->users() ) {
                                if (const CallBase* CB = dyn_cast<CallBase>(U)) {
                                    if (CB->getCalledOperand() == ContrSup) {
                                        has_callsite = true;
                                        break;
                                    }
                                }
                            }
                            if (!has_callsite) continue;
                        }
                        // Add CONTRACT { ... } brace. Its explicitly needed for C(++) to make sure we are not parsing irrelevant annotations,
                        // but for Fortran its already implicit in declare_contract, making it superfluous
                        addContract("CONTRACT { " + CallStr + " }", (Function*)(ContrCall->getArgOperand(0)));
                    } else if (ContrCall->getCalledOperand()->getName() == "declare_value_") {
                        #warning really super duper should find out a less hacky way
                        // If contr value is nullptr, its trivial
                        if (ContrCall->getArgOperand(1) == ConstantPointerNull::getNullValue(PointerType::get(M.getContext(), 0))) {
                            addValueDefinition(CallStr, ContrCall->getArgOperand(1));
                            continue;
                        }

                        // This is the start of a dirty heuristic. If it breaks in the future, good luck to you
                        // Start at the third instr after memmove. This skips the string parameter init (putting it in a struct with its length)
                        Instruction* ImportantInst = CB->getNextNode()->getNextNode()->getNextNode();
                        Value* result = nullptr;

                        // Possibility 1: StoreInst saving an integer into a ptr, where the integer is what we want
                        if (StoreInst* SI = dyn_cast<StoreInst>(ImportantInst)) {
                            if (isa<ConstantInt>(SI->getValueOperand())) {
                                result = SI->getValueOperand();
                            }
                        }

                        // Possibility 2: SExtInst, then stuff, then an InsertValueInst with index 0 where that is what we want
                        if (SExtInst* SEI = dyn_cast<SExtInst>(ImportantInst)) {
                            for (Instruction* cur = SEI; cur && !isa<CallInst>(cur); cur = cur->getNextNode()) {
                                if (InsertValueInst* IVI = dyn_cast<InsertValueInst>(cur)) {
                                    if (IVI->hasIndices() && IVI->getIndices()[0] == 0) {
                                        result = IVI->getInsertedValueOperand();
                                    }
                                }
                            }
                        }

                        // Possibility 3: GEPInst, directly after a StoreInst or LoadInst with correct value
                        if (GetElementPtrInst* GEP = dyn_cast<GetElementPtrInst>(ImportantInst)) {
                            if (StoreInst* SI = dyn_cast<StoreInst>(GEP->getNextNode())) {
                                result = SI->getValueOperand();
                            } else if (LoadInst* LI = dyn_cast<LoadInst>(GEP->getNextNode())) {
                                result = LI->getPointerOperand();
                            }
                        }

                        // Check for Fortran mangling stuff
                        if (!result) {
                            errs() << "Could not decipher call to Declare_Value for " << CallStr << "!\n";
                        } else {
                            if (result->getName().starts_with("_QQ") && isa<GlobalVariable>(result)) {
                                StringRef result_stem = result->getName().split('.').first;
                                for (GlobalVariable& GV : M.globals()) {
                                    if (GV.getName().starts_with(result_stem)) {
                                        addValueDefinition(CallStr, &GV);
                                    }
                                }
                            } else {
                                addValueDefinition(CallStr, result);
                            }
                        }
                    }
                }
            }
        }
    }
}

void ContractManagerAnalysis::addContract(std::string contract, Function* F) {
    std::optional<ContractData> Data = getContractData(contract);
    if (!Data) return;
    if (ContractPassUtility::isDebug()) errs() << "Found contract for function " << F->getName() << " with content: " << contract << "\n";

    // Finally have contract data
    Contract newCtr{F, contract, *Data};

    // Add normal contract
    curDatabase.Contracts.push_back(newCtr);

    // Create and add Linearized Contract
    std::vector<std::shared_ptr<ContractExpression>> PreLin;
    if (newCtr.Data.Pre) PreLin = linearizeContractFormula(newCtr.Data.Pre);
    std::vector<std::shared_ptr<ContractExpression>> PostLin;
    if (newCtr.Data.Post) PostLin = linearizeContractFormula(newCtr.Data.Post);

    LinearizedContract lContract = { F, contract, PreLin, PostLin, newCtr.DebugInfo};
    curDatabase.LinearizedContracts.push_back(lContract);

    // Append tag database
    curDatabase.Tags[newCtr.F].insert(curDatabase.Tags[newCtr.F].end(), newCtr.Data.Tags.begin(), newCtr.Data.Tags.end());
}

void ContractManagerAnalysis::addValueDefinition(std::string name, Value* val) {
    if (ContractPassUtility::isDebug()) {
        WithColor(errs(), HighlightColor::Remark) << "[ContractManager] IR Value \"" << *val  << "\" stored for contract value \"" << name << "\"\n";
    }
    curDatabase.ContractVariableData[name].insert(val);

    // Keep referenced globals alive
    if (GlobalValue* GV = dyn_cast<GlobalValue>(val->stripPointerCasts())) {
        appendToCompilerUsed(*GV->getParent(), {GV});
    }
}

const std::vector<std::shared_ptr<ContractExpression>> ContractManagerAnalysis::linearizeContractFormula(const std::shared_ptr<ContractFormula> contrF) {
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
