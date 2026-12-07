export module MemoryRegistration;
import std;
import LLVMModule;
import BasicTypes;

using namespace llvm;

// Registers stack frames and globals for the dynamic analysis
export class MemoryRegistrationPass : public PassInfoMixin<MemoryRegistrationPass> {
    public:
        PreservedAnalyses run(Module& M, ModuleAnalysisManager& AM) {
            Basic_Types = AM.getResult<BasicTypesAnalysis>(M);

            // Declared by the intrinsics pass, as the contract database refers to them
            allocStackF = M.getFunction("CoVer_AllocStack");
            freeStackF = M.getFunction("CoVer_FreeStack");
            globalRegF = M.getFunction("CoVer_RegisterGlobal");

            registerStack(M);
            registerGlobals(M);
            return PreservedAnalyses::all();
        }

    private:
        BasicTypesAnalysis::BasicTypes Basic_Types;
        Function* allocStackF;
        Function* freeStackF;
        Function* globalRegF;

        void registerStack(Module& M) {
            Function* FrameAddrIntrin = Intrinsic::getOrInsertDeclaration(&M, Intrinsic::frameaddress, {Basic_Types.Ptr_Type});
            Function* StackSaveIntrin = Intrinsic::getOrInsertDeclaration(&M, Intrinsic::stacksave, {Basic_Types.Ptr_Type});
            for (Function& F : M) {
                if (F.isDeclaration()) continue;
                if (F.getFnAttribute("CoVer_Instrumented").getValueAsString() == "y") continue;
                F.addFnAttr("CoVer_Instrumented", "y");
                bool hasAlloca = false;
                for (BasicBlock const& BB : F) {
                    for (Instruction const& I : BB) {
                        if (isa<AllocaInst>(&I)) {
                            hasAlloca = true;
                            break;
                        }
                    }
                }
                if (!hasAlloca) continue;

                IRBuilder<> Builder(&*F.getEntryBlock().getFirstNonPHIOrDbgOrAlloca());

                CallInst* BasePtr = Builder.CreateCall(FrameAddrIntrin, {Basic_Types.getInt(0)}, "base_ptr");
                CallInst* StackPtr = Builder.CreateCall(StackSaveIntrin, {}, "stack_ptr");

                Value* BaseInt = Builder.CreatePtrToInt(BasePtr, Basic_Types.Int64_Type, "base_int");
                Value* StackInt = Builder.CreatePtrToInt(StackPtr, Basic_Types.Int64_Type, "stack_int");

                Value* StackSize = Builder.CreateSub(BaseInt, StackInt, "stack_size");
                Builder.CreateCall(allocStackF, {StackPtr, StackSize});

                EscapeEnumerator EE(F, "", false);
                while (IRBuilder<>* IRB = EE.Next()) {
                    IRB->CreateCall(freeStackF, {StackPtr});
                }
            }
        }

        void registerGlobals(Module& M) {
            Function* mainF = M.getFunction("main");
            if (!mainF || mainF->isDeclaration()) return;
            if (mainF->getFnAttribute("CoVer_GlobalsInstr").getValueAsString() == "y") return;
            mainF->addFnAttr("CoVer_GlobalsInstr", "y");
            BasicBlock::iterator Entry = mainF->getEntryBlock().getFirstNonPHIOrDbgOrAlloca();
            for (GlobalVariable& GV : M.globals()) {
                if (!GV.hasInitializer()) continue;
                if (GV.hasPrivateLinkage() || GV.hasComdat()) continue;
                if (GV.getName().starts_with("llvm.") || GV.getName().starts_with("ContractValueInfo")) continue;
                std::size_t gv_size = M.getDataLayout().getTypeAllocSize(GV.getInitializer()->getType());
                CallInst::Create(globalRegF, {&GV, Basic_Types.getInt64(gv_size)}, "", Entry);
            }
        }
};
