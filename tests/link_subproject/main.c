/* Links against nd100_run alone and runs the machine set-up: see CMakeLists.txt here. */
#include <stdio.h>

#include "nd100_run.h"

int main(int argc, char **argv)
{
    Nd100MachineSettings s;
    char why[256];
    nd100_run_machine_defaults(&s);
    if (nd100_run_machine_start(&s, why, sizeof why) != 0)
    {
        printf("machine start failed: %s\n", why);
        return 1;
    }
    if (argc > 1)
    {
        Nd100RunRequest req = {0};
        Nd100RunResult res;
        (void)nd100_run_program(&req, argv[1], &res, why, sizeof why);
    }
    puts("link_subproject: linked and started");
    return 0;
}
