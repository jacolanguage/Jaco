#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Embeddable Jaco VM C API.
 *
 *   JacoVmHandle* vm = jaco_vm_create();
 *   jaco_vm_run_file(vm, "app.jbc", argc, argv);
 *   jaco_vm_destroy(vm);
 */
typedef struct JacoVmHandle JacoVmHandle;

JacoVmHandle* jaco_vm_create(void);
void jaco_vm_destroy(JacoVmHandle* handle);

int jaco_vm_run_source(JacoVmHandle* handle, const char* source, const char* name, int argc, char** argv);
int jaco_vm_run_file(JacoVmHandle* handle, const char* path, int argc, char** argv);
int jaco_vm_run_bytecode_file(JacoVmHandle* handle, const char* path, int argc, char** argv);

int jaco_vm_last_exit_code(const JacoVmHandle* handle);
const char* jaco_vm_last_error(const JacoVmHandle* handle);

#ifdef __cplusplus
}
#endif
