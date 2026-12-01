// RUN: %CoVerCC %run_compile
// RUN: %run_dynamic
// RUN: %run_coverage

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
// CHECK-COV-DAG: CoVer-Dynamic: Relevant location {{.*}}Coverage-UnexecutedCall.c:14 of error "Local Data Race - Local write" not checked!
// CHECK-COV-DAG: CoVer-Dynamic: Relevant location {{.*}}Coverage-UnexecutedCall.c:15 of error "Local Data Race - Local write" not checked!
