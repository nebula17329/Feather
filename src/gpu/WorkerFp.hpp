#pragma once

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS
#include <xmmintrin.h>
#else
#include <cfenv>
#endif

namespace gdopti::gpu {

#ifdef GEODE_IS_WINDOWS
using FpControl = unsigned;
inline FpControl captureFpControl() { return _mm_getcsr() & ~0x3fu; }
struct WorkerFp {
    unsigned saved = _mm_getcsr();
    explicit WorkerFp(FpControl control) { _mm_setcsr((saved & 0x3fu) | control); }
    ~WorkerFp() { _mm_setcsr(saved); }
};
#else
using FpControl = std::fenv_t;
inline FpControl captureFpControl() {
    FpControl control{};
    std::fegetenv(&control);
    return control;
}
struct WorkerFp {
    FpControl saved = captureFpControl();
    explicit WorkerFp(const FpControl& control) { std::fesetenv(&control); }
    ~WorkerFp() { std::fesetenv(&saved); }
};
#endif

}
