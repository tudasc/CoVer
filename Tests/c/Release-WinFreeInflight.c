// RUN: %CoVerCC %run_compile
// RUN: %run_dynamic
// RUN: %CoVerStdCXX %run_stdcxx_compile
// RUN: %run_stdcxx_dynamic

#include <stdio.h>
#include <stdlib.h>
#include <mpi.h>

int main(int argc, char** argv) {
    int rank;
    int* buf;
    int* winbuf;
    MPI_Win win;

    MPI_Init(NULL, NULL);

    MPI_Comm_rank(MPI_COMM_WORLD, &rank);

    buf = (int*)malloc(sizeof(int));
    MPI_Win_allocate(sizeof(int), sizeof(int), MPI_INFO_NULL, MPI_COMM_WORLD, &winbuf, &win);

    MPI_Win_fence(0, win);
    if (rank == 0) {
        MPI_Get(buf, 1, MPI_INT, 1, 0, 1, MPI_INT, win);
    }
    // Missing closing fence: the get may still be in flight
    MPI_Win_free(&win);

    MPI_Finalize();
    free(buf);
    return 0;
}

// CHECK-LABEL: Running Contract Manager on Module
// CHECK: Contract violation detected!
// CHECK: Possible inflight call at MPI_Win_free
// CHECK: CoVer: Total Tool Runtime

// CHECK-LABEL: CoVer-Dynamic: Initializing...
// CHECK: Contract violation detected!
// CHECK: Possible inflight call at MPI_Win_free

// STDCXX: CoVer-StdCXX: ## Contract violation detected! ##
// STDCXX: CoVer-StdCXX: At function call to MPI_Win_free
// STDCXX: CoVer-StdCXX: Message: Possible inflight call at MPI_Win_free
