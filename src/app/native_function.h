/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_APP_NATIVE_FUNCTION_H
#define DOLRECOMP_APP_NATIVE_FUNCTION_H
#include <stdbool.h>
#include <stdio.h>

int dr_native_function_main(int argc, char** argv);
int dr_native_function_rel_main(int argc,char** argv);
int dr_native_function_rpx_main(int argc, char** argv);
FILE* dr_native_open_output(const char* directory,const char* name);
/* --no-instruction-state omits ABI 4 per-instruction continuation state. */
extern bool dr_native_lean_bodies,dr_native_guarded_addresses;
bool dr_native_take_options(int* argc,char** argv);

#endif
