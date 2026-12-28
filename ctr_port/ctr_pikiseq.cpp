// pikiseq.hed (the BGM/SE sequence table normally linked into the DOL), needed
// by the native audio mixer. The data file is C; wrap it for this C++ build.
extern "C" {
#include "pc_port/audio/pikiseq_data.inc"
}
