// RUN: %CoVerCC %run_compile
// RUN: %run_dynamic
// RUN: %run_coverage
// RUN: %CoVerStdCXX %run_stdcxx_compile
// RUN: %run_stdcxx_dynamic
// RUN: %run_stdcxx_coverage

#include <mpi.h>

int main(int argc, char** argv) {
    MPI_Init(&argc, &argv);
    int rank;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    int buf = 0;
    MPI_Request req;
    if (argc > 1000) {
        MPI_Isend(&buf, 1, MPI_INT, rank, 0, MPI_COMM_WORLD, &req);
        buf = 1;
        MPI_Wait(&req, MPI_STATUS_IGNORE);
    }
    MPI_Finalize();
    return 0;
}

// The static analysis reports the race, but the dynamic analysis never reaches it

// CHECK-LABEL: Running Contract Manager on Module
// CHECK: Contract violation detected!
// CHECK: Local Data Race - Local write

// CHECK-LABEL: CoVer-Dynamic: Initializing...
// CHECK-NOT: Contract violation detected!
// CHECK: Analysis finished.

// No run reached a relevant location, so no run wrote a coverage file
// CHECK-COV: CoVer-Dynamic: Coverage check requested!
// CHECK-COV: CoVer-Dynamic: No coverage data found
// CHECK-COV-NEXT: CoVer-Dynamic: Coverage error detected!
// CHECK-COV-DAG: CoVer-Dynamic: Relevant location {{.*}}Coverage-UnexecutedCall.c:17 of error "Local Data Race - Local write" not checked!
// CHECK-COV-DAG: CoVer-Dynamic: Relevant location {{.*}}Coverage-UnexecutedCall.c:18 of error "Local Data Race - Local write" not checked!

// STDCXX: CoVer contract(s) encountered
// STDCXX-NOT: CoVer-StdCXX: ## Contract violation detected! ##

// STDCXX-COV: CoVer-StdCXX: Coverage check requested!
// STDCXX-COV-NEXT: CoVer-StdCXX: No coverage data found
// STDCXX-COV-NEXT: CoVer-StdCXX: Coverage error detected!
// STDCXX-COV-NEXT: CoVer-StdCXX: Relevant location {{.*}}Coverage-UnexecutedCall.c:17 of error "Local Data Race - Local write" not checked!
// STDCXX-COV-NEXT: CoVer-StdCXX: Relevant location {{.*}}Coverage-UnexecutedCall.c:18 of error "Local Data Race - Local write" not checked!
// STDCXX-COV-NOT: not checked!
