#ifndef MVL_NATIVE_H_
#define MVL_NATIVE_H_
// Programs that also exist as WebAssembly. exec() loads the x86 program as
// always, which sets up its process, and then the WebAssembly copy runs in its
// place, with the same arguments, files and pipes. It asks for system calls the
// way the x86 one would, so there's only one implementation of those. Without
// a copy the x86 program just runs. See native/shim.c for the other side.
#include "blink/machine.h"

// Call after LoadProgram(). Sets m->em_native if there is a copy.
void MvlNativeFind(struct Machine *m, const char *prog, char **argv);

// Runs it. That ends in exit_group() or by a signal, so this only returns if the
// copy can't be started. Then the x86 program is still there to run.
void MvlNativeRun(struct Machine *m);

// Forgets the ones that were still running when the command ended.
void MvlNativeReset(void);

#endif /* MVL_NATIVE_H_ */
