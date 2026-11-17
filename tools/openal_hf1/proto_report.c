/*
Q2PRO-X 1.6 Final HF1 - the x64 side of the 32-bit audio helper protocol gate.

Built for x64 from the same src/client/sound/qal_bridge_proto.h the client is
compiled with, it prints the line the x86 helper prints for `--self-report`.
tools/build_q2prox_openal32_helper.ps1 compares the two: equal lines mean the
helper and the client agree on the protocol version and the shared layout.
*/

#include "../../src/client/sound/qal_bridge_proto.h"

int main(void)
{
    char line[256];
    qalb_identity(line, sizeof(line));
    printf("%s\n", line);
    return 0;
}
