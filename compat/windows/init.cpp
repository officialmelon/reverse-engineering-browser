// Linked into every program: the tools read and write binary records on their
// standard streams.
#include <io.h>
#include <stdio.h>
#include <stdlib.h>

namespace {
const bool binary_streams = [] {
  _setmode(_fileno(stdin), 0x8000);   // _O_BINARY
  _setmode(_fileno(stdout), 0x8000);  // _O_BINARY
  // A crash ends the process; it does not wait for someone to click a dialog.
  _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
  return true;
}();
}  // namespace
