// RUN: %CoVerCC --predefined-contracts --generate-json-report=%t.json %s -o %t_static.exe
// RUN: %CoVerCC --predefined-contracts --instrument-contracts=filtered=%t.json %s -o %t.exe 2>&1 | tee %t.test_out
// RUN: %run_dynamic
// RUN: %run_coverage
// RUN: %CoVerStdCXX --instrument-filtered %run_stdcxx_compile
// RUN: %run_stdcxx_dynamic
// RUN: %run_stdcxx_coverage

// Only the store on the line of the static analysis report is instrumented, which still detects the race
#include <stdio.h>
#include <stdlib.h>
#include <mpi.h>

int main(int argc, char** argv) {
    int rank;
    int* buf;
    MPI_Request req;

    MPI_Init(NULL, NULL);

    MPI_Comm_rank(MPI_COMM_WORLD, &rank);

    buf = (int*)malloc(sizeof(int));
    buf[0] = 42;
    if (rank == 0) {
        MPI_Isend(buf, 1, MPI_INT, 1, 0, MPI_COMM_WORLD, &req);
        *buf = 24;
    } else {
        MPI_Irecv(buf, 1, MPI_INT, 0, 0, MPI_COMM_WORLD, &req);
    }
    MPI_Wait(&req, MPI_STATUS_IGNORE);

    MPI_Finalize();
    return 0;
}

// CHECK-LABEL: Running Contract Manager on Module
// CHECK: Contract violation detected!
// CHECK: Local Data Race - Local write
// CHECK: CoVer: Total Tool Runtime

// CHECK-LABEL: CoVer-Dynamic: Initializing...
// CHECK: Contract violation detected!
// CHECK: Local Data Race - Local write
// Dont check for analysis finished, MPI implementation might crash.

// CHECK-COV: CoVer-Dynamic: Coverage check requested!
// CHECK-COV-NOT: not checked!
// CHECK-COV: CoVer-Dynamic: No coverage errors found.

// STDCXX: CoVer-StdCXX: ## Contract violation detected! ##
// STDCXX: CoVer-StdCXX: Message: Local Data Race - Local write

// STDCXX-COV: CoVer-StdCXX: Coverage check requested!
// STDCXX-COV-NOT: not checked!
// STDCXX-COV: CoVer-StdCXX: No coverage errors found.
