// DUDE ReSTIR DI gather, the PROFILE variant (DIAG r_rtDiGatherProfile, docs/benchmark.md "Frame trace"): restir_di.frag
// compiled with DI_PROFILE 1, whose bits of u_texGen0S.z each remove one piece of the gather (see DI_PROFILE there) so a
// timeDemo A/B times that piece. Loaded instead of restir_di only while the cvar is non-zero (cheap targets on).
#define DI_PROFILE 1
#include "restir_di.frag"
