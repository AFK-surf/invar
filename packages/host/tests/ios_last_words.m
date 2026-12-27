// Linked into each stand-in app scripts/test-ios-edit-menu.sh compiles (not one that Pion builds): as the app exits, it
// waits for what it printed to be read. `simctl launch` drops what it has not read yet when the app ends, off its
// terminal (--console-pty) as off a pipe (--console): on a busy Mac the last lines, `PASS` among them.
#include <termios.h>
#include <unistd.h>

__attribute__((destructor)) static void last_words(void) { tcdrain(STDERR_FILENO); }
