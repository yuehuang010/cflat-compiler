/* Real C fixture for test_program.cb: C stdio writes bypass the CFlat print hook. */
#include <stdio.h>
int c_stdio_say(void) { return printf("c-stdio\n"); }
int c_stdio_callback(int (*fp)(const char*, ...)) { return fp("via-fp\n"); }
