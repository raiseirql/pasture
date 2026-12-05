#include "mlir/Conversion/ArithToLLVM/ArithToLLVM.h"
#include "mlir/Conversion/ControlFlowToLLVM/ControlFlowToLLVM.h"
#include "mlir/Conversion/SCFToControlFlow/SCFToControlFlow.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlow.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Target/LLVMIR/Dialect/Builtin/BuiltinToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Dialect/LLVMIR/LLVMToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Export.h"
#include "mlir/Transforms/Passes.h"

#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Host.h"

using namespace mlir;

int main(int argc, char **argv) {
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();

  MLIRContext ctx{MLIRContext::Threading::DISABLED};
  ctx.loadDialect<LLVM::LLVMDialect>();
  ctx.loadDialect<arith::ArithDialect>();
  ctx.loadDialect<cf::ControlFlowDialect>();
  ctx.loadDialect<scf::SCFDialect>();

  mlir::registerBuiltinDialectTranslation(ctx);
  mlir::registerLLVMDialectTranslation(ctx);

  OpBuilder builder(&ctx);

  Location location = builder.getUnknownLoc();

  OwningOpRef<mlir::ModuleOp> module = ModuleOp::create(location);
  builder.setInsertionPointToEnd(module->getBody());
  auto ty = IntegerType::get(&ctx, 64);
  auto func = LLVM::LLVMFuncOp::create(builder, location, "test", LLVM::LLVMFunctionType::get(ty, {ty}));

  Block *body = func.addEntryBlock(builder);
  builder.setInsertionPointToEnd(body);

  auto ptrTy = LLVM::LLVMPointerType::get(&ctx);

  Value one = LLVM::ConstantOp::create(builder, location, ty, 1);
  Value localValue = LLVM::AllocaOp::create(builder, location, ptrTy, ty, one);

  LLVM::StoreOp::create(builder, location, body->getArgument(0), localValue);

  Value zeroValue = LLVM::ConstantOp::create(builder, location, ty, 0);

  Value condValue = arith::CmpIOp::create(builder, location, arith::CmpIPredicate::sgt, body->getArgument(0), zeroValue);

  auto ifValue = scf::IfOp::create(builder, location, condValue);

  Value oneValue = LLVM::ConstantOp::create(builder, location, ty, builder.getI64IntegerAttr(1));

  builder.setInsertionPointToStart(ifValue.thenBlock());

  Value twoValue = arith::AddIOp::create(builder, location, ty, oneValue, oneValue);
  Value loadValue = LLVM::LoadOp::create(builder, location, ty, localValue);
  Value stepValue = arith::AddIOp::create(builder, location, ty, loadValue, twoValue);

  LLVM::StoreOp::create(builder, location, stepValue, localValue);

  builder.setInsertionPointToEnd(body);

  Value postValue = LLVM::LoadOp::create(builder, location, ty, localValue);
  Value returnValue = arith::AddIOp::create(builder, location, ty, postValue, oneValue);

  LLVM::ReturnOp::create(builder, location, ArrayRef(returnValue));

  llvm::Triple triple = llvm::Triple(llvm::sys::getDefaultTargetTriple());
  //llvm::Triple triple = llvm::Triple("spirv64-amd-amdhsa");
  //llvm::Triple triple = llvm::Triple("amdgpu12.50-amd-amdhsa");

  std::string error;
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);

  llvm::TargetOptions targetOptions;
  llvm::TargetMachine* targetMachine = target->createTargetMachine(triple, "", "", targetOptions, llvm::Reloc::Model::PIC_, {}, llvm::CodeGenOptLevel::Aggressive);

  ModuleOp zz = *module;
  (*module)->setDiscardableAttr(LLVM::LLVMDialect::getTargetTripleAttrName(), StringAttr::get(&ctx, targetMachine->getTargetTriple().str()));
  (*module)->setDiscardableAttr(LLVM::LLVMDialect::getDataLayoutAttrName(), StringAttr::get(&ctx, targetMachine->createDataLayout().getStringRepresentation()));

  PassManager pm(&ctx);

  pm.addPass(createPrintIRPass());
  pm.addPass(createCanonicalizerPass());
  pm.addPass(createCSEPass());
  pm.addPass(createPrintIRPass());
  pm.addPass(createSCFToControlFlowPass());
  pm.addPass(createPrintIRPass());
  pm.addPass(createConvertControlFlowToLLVMPass());
  pm.addPass(createPrintIRPass());
  pm.addPass(createArithToLLVMConversionPass());

  if (failed(pm.run(*module))) {
    llvm::dbgs() << "failed to run pass manager\n";
  }

  llvm::LLVMContext llvmContext;
  std::unique_ptr<llvm::Module> llvmModule = mlir::translateModuleToLLVMIR(*module, llvmContext, "test");

  llvm::dbgs() << *module << "\n";
  llvm::dbgs() << *llvmModule << "\n";

  llvm::LoopAnalysisManager loopAnalysisManager;
  llvm::FunctionAnalysisManager functionAnalysisManager;
  llvm::CGSCCAnalysisManager cgsccAnalysisManager;
  llvm::ModuleAnalysisManager moduleAnalysisManager;

  llvm::PassBuilder passBuilder(llvmContext, targetMachine);

  passBuilder.registerLoopAnalyses(loopAnalysisManager);
  passBuilder.registerFunctionAnalyses(functionAnalysisManager);
  passBuilder.registerCGSCCAnalyses(cgsccAnalysisManager);
  passBuilder.registerModuleAnalyses(moduleAnalysisManager);

  passBuilder.crossRegisterProxies(loopAnalysisManager, functionAnalysisManager, cgsccAnalysisManager, moduleAnalysisManager);

  llvm::ModulePassManager modulePassManager = passBuilder.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3);

  modulePassManager.run(*llvmModule, moduleAnalysisManager);

  llvm::dbgs() << *llvmModule << "\n";

  llvm::legacy::PassManager passManager;

  std::string assembly;
  {
    llvm::raw_string_ostream stream(assembly);
    llvm::buffer_ostream pstream(stream);

    targetMachine->addPassesToEmitFile(passManager, pstream, nullptr, llvm::CodeGenFileType::AssemblyFile);

    passManager.run(*llvmModule);
  }

  llvm::dbgs() << assembly << "\n";

  return 0;
}
