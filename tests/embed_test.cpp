#include <cstdio>

#include "jaco/Embed.hpp"

int main() {
    JacoVmHandle* machine = jaco_vm_create();
    const char* source =
        "fn main() -> i32 {\n"
        "    __writeln(\"embedded!\")\n"
        "    return 0\n"
        "}\n";
    int code = jaco_vm_run_source(machine, source, "embedded", 0, nullptr);
    if (code != 0) {
        std::printf("embed error: %s\n", jaco_vm_last_error(machine));
    }
    jaco_vm_destroy(machine);
    return code;
}
