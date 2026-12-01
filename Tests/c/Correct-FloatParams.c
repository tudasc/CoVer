// RUN: %CoVerCC %run_compile
// RUN: %run_dynamic

#include <stdio.h>
#include <mpi.h>
#include "Contracts.h"

// Calls to functions with contracts are forwarded by the runtime analysis, which has to pass on floating-point values
float scale(float f, double d, int i) CONTRACT(PRE { call!(MPI_Init) MSG "Missing Initialization call" });
double scale_double(double d, float f) CONTRACT(PRE { call!(MPI_Init) MSG "Missing Initialization call" });

float scale(float f, double d, int i) { return f * i + (float)d; }
double scale_double(double d, float f) { return d * f; }

int main(int argc, char** argv) {
    MPI_Init(NULL, NULL);
    printf("Result: %g %g\n", scale(1.5f, 0.25, 3), scale_double(2.5, -1.5f));
    MPI_Finalize();
    return 0;
}

// CHECK-LABEL: Running Contract Manager on Module
// CHECK-NOT: Contract violation detected!
// CHECK: CoVer: Total Tool Runtime

// CHECK-LABEL: CoVer-Dynamic: Initializing...
// CHECK-NOT: Contract violation detected!
// CHECK: Result: 4.75 -3.75
// CHECK-NOT: Contract violation detected!
