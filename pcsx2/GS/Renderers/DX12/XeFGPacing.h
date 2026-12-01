#pragma once

// fg-exp: per-frame pacing of XeFG multi frame generation above 2x on non-Intel GPUs.
//
// Ported from the OptiScaler fork by Coldwood1026 (OptiScaler/proxies/XeFGPacing.h, GPL-3.0,
// modified 2026-09-12, https://github.com/Dedushque/OptiScaler/pull/1). Changes for PCSX2
// (2026-11-26): logging goes to framegen.log, the enable switch is a parameter instead of
// OptiScaler's config, and Uninstall() restores the thunks so 2x runs on the stock library.
// Offsets are for libxess_fg.dll 1.3.1.78 (XeSS SDK 3.0.2); every thunk is compared before it is
// written. Needs proper testing in PCSX2.
//
// Original notes follow.

// Spreads Intel's generated frames out in time, so that multi frame generation
// above 2X stops arriving as one clump followed by a gap.
//
// The provider already knows what the spacing should be. Once per burst it
// works out how long a real frame took and divides it by the number of frames
// the burst will deliver:
//
//     0x220254  mov  r9, [r8+8]        ; count = generated frames in this burst
//     0x220258  lea  rcx, [r9+1]       ; count + 1 = the multiplier
//     0x22025E  mov  rax, [rbp-0x41]   ; duration of the real frame
//     0x220262  div  rcx
//     0x220265  mov  r12, rax          ; -> duration / multiplier, per frame
//
// but then the present loop that follows hands every generated frame straight
// to the swapchain back to back:
//
//     0x220280  ...                    ; loop over rbx = 1 .. count-1
//     0x2202E8  call 0x1800025c0       ; -> jmp 0x18021f730, present one frame
//     0x2202ED  ...
//     0x22030A  jb   0x180220280
//
// and `r12` is not consumed until the loop has finished, by the FPS limiter
// block at 0x220317 - which is itself only reached when count > 2 and two other
// conditions hold. So the burst goes out as fast as the swapchain accepts it and
// the limiter then holds the *last* frame of the burst back, which is what reads
// as frames being bunched up and out of order above 2X.
//
// The last frame is not presented from the loop at all. It goes out from the
// call at 0x220462, after the loop and after the provider has submitted the
// burst, so it needs pacing of its own:
//
//     0x220411  call 0x180003100       ; -> jmp 0x18021ee30, submit the burst
//     0x220445  mov  byte [rsp+0x30], 0
//     0x220462  call 0x1800025c0       ; present the last generated frame
//
// Fixing it means pacing each generated frame, which means getting in between
// the loop and the present. Every one of those presents goes through the 5 byte
// thunk at 0x25C0, and that thunk is followed by 11 bytes of int3 padding, so
// it is 16 bytes that contain nothing but a jump. That is room for a 14 byte
// `jmp qword ptr [rip+0]`, so the thunk can be redirected anywhere in the
// address space without relocating a single instruction and without a code cave.
//
// The thunk has two other callers (0x220A52, 0x220DAD), so the detour checks
// _ReturnAddress() and paces only the two sites above; every other present is
// forwarded untouched.
//
// The spacing is not invented here. The provider has a frame scheduler of its
// own - it just never calls it for the frames the loop presents, only for the
// burst's last one. So each of those presents is handed to 0x21EE30 with the
// arguments the present path already has, and the provider works out the
// presentation time itself. A wall clock does the same job when the scheduler
// cannot be reached; waiting on the provider's D3D12 fence as well was tried and
// then removed, see 08-PACING.md §7.7 for the measurements that killed it.

#include <intrin.h>
#include <windows.h>
#include <dwmapi.h> // types only; DwmGetCompositionTimingInfo is loaded at run time
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <d3d12.h>
#include "fmt/format.h"
#include "GS/GSMotionVectors.h"

// fmt-style logging into framegen.log. A format error must never unwind out of a present hook.
#define XEFG_PACING_LOG(...)                                                       \
	do                                                                             \
	{                                                                              \
		try                                                                        \
		{                                                                          \
			GSFrameGenLog::Write("[pacing-mfg] %s", fmt::format(__VA_ARGS__).c_str()); \
		}                                                                          \
		catch (...)                                                                \
		{                                                                          \
		}                                                                          \
	} while (0)

namespace XeFGPacing
{
// --- provider internals, libxess_fg.dll 1.3.1.78 ------------------------

constexpr uint32_t PresentThunkRva = 0x25C0;
constexpr uint32_t NativePresentRva = 0x21F730;

// Return address of the `call` in the burst loop - i.e. the exact identity
// of the call site we want to pace.
constexpr uint32_t PacedCallerRva = 0x2202ED;

// The burst's last generated frame is not presented from the loop. It goes
// out after the loop and after the provider's own submit, from the call at
// 0x220462, with the same burst in arg5 but a different arg6 and arg7 = 0
// instead of 1:
//
//     0x220445  mov  byte ptr [rsp+0x30], 0   ; arg7 = 0
//     0x220462  call 0x25c0
//
// Left alone, every burst ends with two frames carrying the same timestamp:
// at 4X the delivered pattern is 0, i, 2i, 2i instead of 0, i, 2i, 3i.
constexpr uint32_t LastFrameCallerRva = 0x220467;

// fg-exp: the burst's real frame is presented from the app thread through this site (return address of the
// thunk call), every frame, right after the previous burst's last generated frame. Measured at 3x with sync
// interval 0: real at +0, first generated at +8.9 ms, second at +14.4 ms, next real at +16.7 ms - so two
// presents 2.3 ms apart, and DWM drops one of them whenever no vblank falls in between (phase dependent:
// some runs dropped 15% of the frames, others none). See PhaseCorrect().
constexpr uint32_t RealFrameCallerRva = 0x220DB2;

// The provider does space that last frame itself - but only from the limiter
// block at 0x220317, and only when all three of its conditions hold:
//
//     0x220317  cmp  byte  ptr [rsi + 0x340], 0   ; enabled
//     0x220324  cmp  qword ptr [r8 + 8], 2        ; count > 2, i.e. 4X up
//     0x22032F  cmp  dword ptr [r8 + 0x28], 0     ; per-burst field is 0
//
// Mirroring the condition keeps exactly one of us waiting on that frame
// rather than two waits stacking into one long frame.
constexpr uint32_t LimiterEnabledOffset = 0x340;
constexpr uint32_t BurstLimiterField = 0x28;

// There is a D3D12 fence in the swapchain context (ctx+0x328, event at
// ctx+0x330) and the provider knows how to wait on it properly - see
// 0x21EEF2..0x21EF2D, and the fence value it waits for is looked up out of a
// 9 entry ring at ctx+0x168. Waiting on that same fence from here was tried
// and **removed again**: `WaitForSingleObject` rounds a short timeout up to
// the system timer tick, so every wait that expired overshot by ~7 ms, over
// half of them expired, and the measured gap between generated frames ended
// up 30-40% above the target the pacing was aiming for. The full numbers and
// the reasoning are in 08-PACING.md §4.6 and §7.7.
//
// The wall clock is now only the fallback, used when the scheduler below
// cannot be reached. Its real frame period is measured across two frames
// whose spacing is set by the scheduler's own timebase instead of being
// imposed, so it is reported rather than used to decide anything.

// --- the provider's own frame scheduler --------------------------------

// 0x3100 is another entry in the same thunk table as 0x25C0, and it is not
// what it looks like from inside 0x21EE30. That function is not "wait for
// the fence" - the fence wait is a short block it can skip. What it really
// does is schedule the frame: look the frame's record up in the ring at
// ctx+0x168 by burst->tag, stamp it with the current counter, then have
// 0x224B30 (via 0x3430) compute a presentation time from
//
//     f * arg5 / (count + 1) * K   clamped against  arg5 * *(arg4+8) / (count+1)
//     ... +/- corrections read out of the record
//
// and hand that time to 0x7A30. Its arg5 is the frame's *index* in the
// burst, and the provider's own call site (0x220411) passes burst->count -
// the index of the last generated frame, which is the only one that site is
// responsible for. So above 2X every intermediate frame goes out with no
// presentation time computed for it at all, which is a much better
// explanation of the ordering trouble than the missing fence wait was.
//
// All five of its arguments are reachable from the present's own arguments:
// arg2 is the burst (present arg5 - 0x38), arg5 is the index the loop is
// already walking, arg3 is burst[0xC0] & 1, and arg4 is what 0x4DA0 writes
// when given the ring:
//
//     0x22023D  lea  r14, [rsi + 0x168]   ; ring = ctx + 0x168
//     0x220244  lea  rdx, [rbp - 0x49]
//     0x220248  mov  rcx, r14
//     0x22024B  call 0x4da0               ; -> arg4
//
// This is what dashdogy's patch does - one schedule call per generated
// frame. He rebuilds those arguments through a 1500 byte helper (0x3F570)
// because he hooks without the present's arguments in hand; from inside the
// present they are free.
//
// A run with only a forwarding detour on the thunk confirmed all of it
// before any of this was written: index came back equal to the burst count
// every time, the gate byte equalled burst[0xC0] & 1 every time, and the
// arg4 block was the same non-null pointer with a fresh median each frame.
//
// ScheduleFrame is the call. It is made for frames 1..count-1 only - the
// provider's own site keeps the last one.
constexpr uint32_t SchedThunkRva = 0x3100;
constexpr uint32_t SchedFnRva = 0x21EE30;

// arg2 of the scheduler is present arg5 - 0x38, so the gate byte the
// present path reads into r8 at 0x22040A sits at 0xC0 of it.
constexpr uint32_t BurstGateOffset = 0xC0;

// The scheduler is not always on. Its entry gate is 0xdbb0 -> 0x21ed40, and
// the whole of it is two bytes of the context:
//
//     0x21ED40  cmp   byte ptr [rcx + 0x340], 0
//     0x21ED47  je    0x21ed4c
//     0x21ED49  xor   al, al                    ; [ctx+0x340] != 0 -> false
//     0x21ED4B  ret
//     0x21ED4C  movzx eax, byte ptr [rcx + 0x341] ; else return [ctx+0x341]
//
// 0x21EE30 then does `test al, al; je 0x21efa7`, i.e. it bails unless that
// second byte is set too. And 0x340 is the same byte the provider's FPS
// limiter is gated on (0x220317 `cmp byte ptr [rsi + 0x340], 0`), so the two
// are mutually exclusive by construction: when the limiter owns the pacing,
// the scheduler is off. Calling into it anyway is a silent no-op, which is
// exactly what a build that trusts the hook alone would do.
constexpr uint32_t SchedLimiterOffset = 0x340;
constexpr uint32_t SchedEnableOffset = 0x341;

// arg4 comes out of 0x4DA0, which is a thunk for 0x224CF0. That function
// walks the nine slot ring inside the container at ctx+0x168 and hands back
// the median duration of its slots. Disassembled in full (318 bytes,
// 0x224CF0..0x224E2E) it has exactly three stores through the out pointer:
//
//     0x224DD1  mov     [r14], rbx      ; number of usable samples
//     0x224DD4  mov     [r14 + 8], rax  ; the median itself
//     0x224DE6  movups  [r14], xmm6     ; ...or 16 zero bytes, when none
//
// so the block is 16 bytes and nothing more. 0x224B30 only ever reads +8 off
// it (`imul rax, [r14 + 8]` at 0x224B7B) - the +0x14 and +0x20 it also
// touches are fields of the ring record, not of this. That settles the one
// thing that had to be known before calling it, and it matches what the
// observation run showed: +0 unread, +8 a plausible duration.
constexpr uint32_t RingSnapshotFnRva = 0x224CF0;
constexpr uint32_t RingOffset = 0x168;

// Every frame that gets a deadline ends up waiting in 0x7A30 -> 0x225070,
// and the value it waits on is produced by 0x3430 -> 0x224B30. That function
// is the whole of the provider's timing model:
//
//     deadline = base
//              + min( index * median / (count + 1),          ; nanoseconds
//                     f * index / (count + 1) * 1000000 )   ; ms -> ns
//              - recv * 1000000
//
// where `median` is the ring half of arg4 (`[r9 + 8]`), `recv` is
// `(float)[lookup + 0x14]`, f is `clamp(ring[0x1B8], 0.125, 500.0)` read as
// a float in milliseconds, and `base` is a nanosecond timestamp written in
// exactly one place: the fence block, which only runs when
// `gate != 0 && index == 1`.
//
// Two consequences, both of them visible in a run:
//
//   * `base` is fresh only for index 1. For every other index it is whatever
//     that stack slot happened to hold, so the provider's own call - the one
//     that carries index == count, which above 2X is the only call it makes -
//     computes its deadline from garbage. 2X is the one multiplier where its
//     own call has index 1, and it is the one multiplier that ever worked.
//   * the min() clamps the step down to f, and f is smaller than a real frame
//     interval. Measured at 4X: 8.5 ms against a 20.6 ms frame, so the step
//     came out at 2.13 ms where the burst needed 5.03 ms and its frames were
//     pushed out in a clump instead of spread.
//
// Both are repaired at one choke point, because 0x3430 is called once per
// scheduled frame - ours and the provider's alike - and it hands back a
// writable out pointer. See TsDetour.
constexpr uint32_t TimestampThunkRva = 0x3430;
constexpr uint32_t TimestampFnRva = 0x224B30;

// The float 0x224B30 clamps, at ring + 0x1B8. Read here only to work out how
// much the min() removed; the value itself is never written.
constexpr uint32_t RingMeasuredOffset = 0x1B8;

inline const uint8_t TimestampThunkExpected[16] = {
    0xE9, 0xFB, 0x16, 0x22, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};

inline const uint8_t SchedThunkExpected[16] = {
    0xE9, 0x2B, 0xBD, 0x21, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};

// The provider's own jmp plus the int3 padding that follows it.
constexpr uint32_t PresentThunkSize = 16;

inline const uint8_t PresentThunkExpected[PresentThunkSize] = {
    0xE9, 0x6B, 0xD1, 0x21, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
};

// int64_t present(void* ctx, uint32_t a2, uint32_t a3, uint64_t a4,
//                 void* arg5, void* arg6, uint64_t arg7)
//
// The argument names are the register/stack slots the burst loop fills in at
// 0x2202C3..0x2202D5; only arg5/arg6/arg7 are looked at (see TryPace).
using PresentFn = int64_t (*)(void*, uint32_t, uint32_t, uint64_t, void*, void*, uint64_t);

// How many real frame periods to keep for the median.
constexpr int32_t SampleCount = 15;

inline uint8_t* g_base = nullptr;
inline PresentFn g_native = nullptr;
inline bool g_enabled = false;

// Written and read only by the swapchain present thread; the install path
// runs before the provider is ever entered.
inline LARGE_INTEGER g_freq {};
inline int64_t g_lastBurstQpc = 0;
inline int64_t g_periodNs = 0;
inline int64_t g_intervalQpc = 0;
inline int64_t g_targetQpc = 0;
inline int64_t g_samples[SampleCount] {};
inline int32_t g_sampleCount = 0;
inline int32_t g_samplePos = 0;
inline int64_t g_pacedFrames = 0;
inline int64_t g_pacedBursts = 0;
inline bool g_loggedFirstBurst = false;

// bool sched(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index)
//
// and the block 0x4DA0 fills, which is a 16 byte {sample count, median} pair.
using SchedFn = bool (*)(void*, void*, uint8_t, void*, uint32_t);
using RingSnapshotFn = void* (*) (void*, void*);

inline SchedFn g_schedNative = nullptr;
inline RingSnapshotFn g_ringSnapshot = nullptr;

// Logging is bounded on purpose: three lines per multiplier is enough to see
// the schedule go out, and this runs on the present thread.
inline int32_t g_schedLogged = 0;
inline uint64_t g_schedLastIndex = ~0ull;
inline int64_t g_schedCalls = 0;

// Whether the call was refused (its gate said no) and how long it spent
// inside. The refusals are the whole point: a refused call and a completed
// one are indistinguishable from the outside, and pretending otherwise is
// what made the previous build quietly do nothing.
inline int64_t g_schedRefused = 0;
inline int64_t g_schedWaitQpc = 0;
inline int64_t g_lastMultiplier = 0;

// Blocking the current burst has cost so far, and what is left of the period
// once that is taken back out of it. See RenderTimeMs.
inline int64_t g_burstBlockQpc = 0;
inline int64_t g_renderTimeNs = 0;

// What the provider was handed as `frameRenderTime`, in milliseconds.
// XeFG_Dx12.cpp is the only caller. Recorded rather than returned because the
// pacing report is where it needs to be visible, next to the period it came
// out of - that pairing is the entire point of the change.
inline double g_fedFrameTimeMs = 0.0;

constexpr int32_t SchedLogLimit = 12;

// void* timestamp(void* a1, int64_t* out, void* lookup, void* timing,
//                 uint32_t index, uint32_t countPlus1)
//
// The fifth and sixth arguments arrive on the stack and are the two the
// formula divides by, which is what makes this hook able to identify a frame
// without any of the burst's own state.
using TimestampFn = void* (*) (void*, int64_t*, void*, void*, uint32_t, uint32_t);

inline TimestampFn g_tsNative = nullptr;

// ctx + 0x168, captured whenever a frame is scheduled. Until the first of
// those the deadline hook leaves the provider's own arithmetic alone.
inline uint8_t* g_ring = nullptr;

// The schedule TsDetour hands out, in nanoseconds. `g_burstStepNs` is the
// step the burst wants - median / (count + 1) - and is held fixed for the
// whole burst so its frames cannot drift apart from each other.
inline int64_t g_nextDeadlineNs = 0;
inline int64_t g_burstStepNs = 0;
inline uint32_t g_lastTsIndex = 0;
inline uint32_t g_lastTsCountPlus1 = 0;

inline int64_t g_tsCalls = 0;
// Closed-loop phase correction added to every generated frame's deadline (nanoseconds, provider clock; only
// differences are used, so the clock domain does not matter). g_realQpc: when the last real frame went out.
inline int64_t g_phaseCorrNs = 0;
inline int64_t g_realQpc = 0;
inline bool g_realSeen = false;
inline double g_phaseErrSumMs = 0.0;
inline int64_t g_phaseErrCount = 0;
// How long after the real frame XeFG has its first generated frame ready (smoothed, biased high), the lag the
// burst actually aims for, and the step between the generated frames that follows from it. 0 = not in use.
inline int64_t g_readyLagNs = 0;
inline int64_t g_firstLagNs = 0;
inline int64_t g_genStepNs = 0;
inline int64_t g_phaseHeld = 0;
// Vblank phase lock (VBlankLock): set by the frame generation code, null leaves the limiter alone.
inline void (*g_nudgeFrameLimiter)(int64_t ns) = nullptr;
// Set by the frame generation code when presenting for VRR: no fixed vblank, so no vblank lock.
inline bool g_vrr = false;
// Set when the shown rate is the display's maximum (60 x 3 on 180 Hz) in fullscreen VRR mode: see VBlankLock.
inline bool g_ceiling = false;
// The dynamic multiplier is alternating two values: no fixed place in the refresh interval to lock to.
inline bool g_fractional = false;
// Fullscreen on the fixed path below that: a present queue that filled up is drained, then the vblank lock goes on.
inline bool g_fixedFullscreen = false;
// How long the real frames' Present has been blocking (ms per frame, smoothed), set by the frame generation code.
inline double g_blockMs = 0.0;
// Average time the native presents of a burst took, all together: this is what a full present queue shows in. g_blockMs also
// has the waits for the burst itself.
inline double g_nativeMs = 0.0;
// When the application entered Present, 0 outside of it. Present waits there for the previous burst to finish, so a
// generated frame must not be held back any longer once the next real frame has been waiting (WallPace).
inline std::atomic<int64_t> g_appPresentQpc {0};
// A burst is being shown: its last present, the rendered frame itself, is still to come.
inline std::atomic<bool> g_burstOpen {false};
inline std::atomic<uint32_t> g_burstWaits {0}, g_burstTimeouts {0};
inline std::atomic<int64_t> g_released {0};
// Bursts left with the GPU feedback aiming earlier (GpuFb::Lead). It moves the burst later, up to filling the whole frame, so in a game that mixes
// 16 and 33 ms frames the last generated frame is still waiting when the next real frame arrives, and after a few short
// frames in a row XeFG shows it with the content of another moment (a one frame flash). Measured headless on such a game:
// 8 of those in 34 s with the feedback, 0 without. After a late burst the feedback aims earlier for a while. Needs
inline int64_t g_fbHold = 0;
inline int64_t g_fbHolds = 0;
inline double g_vbErrSumMs = 0.0;
inline double g_vbAbsErrSumMs = 0.0;
inline int64_t g_vbCount = 0;
inline int64_t g_vbRefreshQpc = 0;
// Where the real frame should have presented this burst (on the vblank grid), 0 when unknown. WallPace times the
// generated frames from it rather than from the real present, so the real frame's jitter does not move them.
inline int64_t g_anchorQpc = 0;
inline int64_t g_tsRebased = 0;
inline int64_t g_tsClamped = 0;

// The provider's own gate, transcribed. Nothing is handed to the scheduler
// unless it would actually run.
inline bool SchedulerUsable(void* ctx)
{
    const auto* ctxBytes = static_cast<const uint8_t*>(ctx);

    return ctxBytes[SchedLimiterOffset] == 0 && ctxBytes[SchedEnableOffset] != 0;
}

// Measured spacing between two consecutive paced frames, and the window the
// numbers are reported over. The gap is the only direct evidence that the
// frames come out evenly - everything else here is a claim about intent.
inline int64_t g_lastPacedQpc = 0;
inline int64_t g_gapSumQpc = 0;
inline int64_t g_gapMinQpc = 0;
inline int64_t g_gapMaxQpc = 0;
inline int32_t g_gapCount = 0;
inline int64_t g_statsDeadline = 0;

constexpr int64_t StatsWindowNs = 5000000000LL; // 5 s

inline int64_t NsFromQpc(int64_t delta) { return g_freq.QuadPart > 0 ? (delta * 1000000000LL) / g_freq.QuadPart : 0; }

inline int64_t QpcFromNs(int64_t ns) { return g_freq.QuadPart > 0 ? (ns * g_freq.QuadPart) / 1000000000LL : 0; }

inline double MsFromQpc(int64_t qpc) { return g_freq.QuadPart > 0 ? (qpc * 1000.0) / g_freq.QuadPart : 0.0; }

// GPU feedback for WallPace. A frame reaches the screen at the first composition after its GPU work is done, not
// when it is presented, and the first generated frame of a burst finishes far later than the rest: it waits for
// the next real frame to be rendered (and at low load the GPU clocks down). Measured with PresentMon at 3x with
// the game at 30 fps on 180 Hz: real frame ready 0.5 ms after its present, first generated frame 5 to 12 ms, the
// others 0.5 ms; the first one then showed a refresh late and the cadence went 3-2-1 refreshes instead of 2-2-2.
// So after every present a fence is signalled on the queue XeFG presents on, a thread stamps when the GPU passes
// it, and each burst position k gets its own present offset, adjusted until its GPU-done time lands at
//     R done + first + (k - 1) * (period - first) / (multiplier - 1)
// where `first` starts at one step and only grows when the first generated frame was presented as soon as it was
// ready and still finished late (it cannot be earlier, so the rest of the burst is spread over what is left).
// Needs proper testing on other GPUs and with VRR.
namespace GpuFb
{
    constexpr int RingSize = 256;
    constexpr int MaxPos = 6;
    struct Entry
    {
        uint64_t fence = 0;
        int64_t burst = 0;
        int32_t pos = 0;
        int32_t waited = 0;
        int64_t m = 0;
        int64_t presentQpc = 0;
        int64_t anchorQpc = 0;
        std::atomic<int64_t> done {0};
    };
    inline Entry g_ring[RingSize];
    inline SRWLOCK g_lock = SRWLOCK_INIT;
    inline ID3D12CommandQueue* g_queue = nullptr;
    inline ID3D12Fence* g_fence = nullptr;
    inline uint64_t g_fenceValue = 0;
    inline std::atomic<uint64_t> g_written {0};
    inline uint64_t g_processed = 0;
    inline HANDLE g_newEntry = nullptr;
    inline HANDLE g_thread = nullptr;
    inline std::atomic<bool> g_run {false};
    inline int64_t g_burst = 0;
    // Set by WallPace for the present it just paced (present thread only), -1 when none.
    inline int32_t g_curPos = -1;
    inline int32_t g_curWaited = 0;
    inline int64_t g_lastTargetQpc = 0;
    // Control state, written on the real frame's thread, read by WallPace.
    inline int64_t g_offNs[MaxPos] {};
    inline int64_t g_firstNs = 0;
    inline int64_t g_d0Ns = 0;
    inline int32_t g_relearn = 0; // bursts left to learn fast: the rate of the game has just changed
    inline int64_t g_multiplier = 0;
    inline int64_t g_curBurst = -1;
    inline int64_t g_curRealDone = 0;
    inline double g_errSumMs[MaxPos] {};
    inline int64_t g_errCount[MaxPos] {};

    inline bool Active() { return g_fence != nullptr && g_queue != nullptr; }

    inline DWORD WINAPI Waiter(void*)
    {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        uint64_t i = 0;
        while (g_run.load(std::memory_order_acquire))
        {
            const uint64_t w = g_written.load(std::memory_order_acquire);
            if (i >= w)
            {
                WaitForSingleObject(g_newEntry, 20);
                continue;
            }
            if (w - i > RingSize)
                i = w - RingSize;
            Entry& e = g_ring[i % RingSize];
            const uint64_t v = e.fence;
            if (g_fence->GetCompletedValue() < v)
            {
                g_fence->SetEventOnCompletion(v, ev);
                WaitForSingleObject(ev, 50);
                if (g_fence->GetCompletedValue() < v)
                    continue;
            }
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            e.done.store(t.QuadPart, std::memory_order_release);
            i++;
        }
        CloseHandle(ev);
        return 0;
    }

    // Called when XeFG attaches (device and the queue it presents on) and with nullptrs before it detaches.
    inline void SetQueue(ID3D12Device* device, ID3D12CommandQueue* queue)
    {
        if (g_thread)
        {
            g_run.store(false, std::memory_order_release);
            SetEvent(g_newEntry);
            WaitForSingleObject(g_thread, 2000);
            CloseHandle(g_thread);
            g_thread = nullptr;
        }
        AcquireSRWLockExclusive(&g_lock);
        if (g_fence)
            g_fence->Release();
        g_fence = nullptr;
        g_queue = nullptr;
        ReleaseSRWLockExclusive(&g_lock);
        for (int k = 0; k < MaxPos; k++)
            g_offNs[k] = 0;
        g_firstNs = 0;
        g_d0Ns = 0;
        g_multiplier = 0;
        g_curBurst = -1;
        if (!device || !queue)
            return;
        ID3D12Fence* fence = nullptr;
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return;
        if (!g_newEntry)
            g_newEntry = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        AcquireSRWLockExclusive(&g_lock);
        g_fenceValue = 0;
        g_written.store(0, std::memory_order_release);
        g_processed = 0;
        g_fence = fence;
        g_queue = queue;
        ReleaseSRWLockExclusive(&g_lock);
        g_run.store(true, std::memory_order_release);
        g_thread = CreateThread(nullptr, 0, &Waiter, nullptr, 0, nullptr);
    }

    // Right after a present returned: marks the point on the GPU timeline where that frame is done.
    inline void Record(int32_t pos, int32_t waited, int64_t presentQpc, int64_t anchorQpc)
    {
        AcquireSRWLockExclusive(&g_lock);
        if (g_queue && g_fence)
        {
            const uint64_t v = ++g_fenceValue;
            if (SUCCEEDED(g_queue->Signal(g_fence, v)))
            {
                const uint64_t w = g_written.load(std::memory_order_relaxed);
                Entry& e = g_ring[w % RingSize];
                e.done.store(0, std::memory_order_relaxed);
                e.fence = v;
                e.burst = g_burst;
                e.pos = pos;
                e.waited = waited;
                e.m = g_lastMultiplier;
                e.presentQpc = presentQpc;
                e.anchorQpc = anchorQpc;
                g_written.store(w + 1, std::memory_order_release);
                SetEvent(g_newEntry);
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }

    // While late bursts are being avoided (g_fbHold), the frames after the real one go earlier. With alternating multipliers
    // the last one goes a third of a step earlier and the others in proportion: there every longer burst ends late, and half
    // a step for all of them left a short gap after the real frame and a long one before the next. Needs proper testing.
    inline int64_t Lead(int64_t m, int64_t pos)
    {
        if (g_fbHold <= 0)
            return 0;
        if (g_fractional)
            return g_periodNs / m * 3 / 10 * pos / (m - 1);
        return std::min<int64_t>(2500000, g_periodNs / m / 2);
    }

    inline int64_t GenStep(int64_t period, int64_t m) { return (period - g_firstNs) / (m - 1); }
    inline int64_t Desired(int64_t pos, int64_t period, int64_t m) { return g_firstNs + (pos - 1) * GenStep(period, m); }

    // What was learnt for each multiplier, so that going back and forth between two of them (dynamic multiplier) does
    // not start over every time.
    inline void Select(int64_t m, int64_t period)
    {
        static int64_t s_first[MaxPos + 1] {}, s_off[MaxPos + 1][MaxPos] {}, s_step[MaxPos + 1] {};
        const int64_t step = period / m;
        if (m > MaxPos)
            return;
        if (m != g_multiplier)
        {
            if (g_multiplier > 2 && g_multiplier <= MaxPos)
            {
                s_first[g_multiplier] = g_firstNs;
                memcpy(s_off[g_multiplier], g_offNs, sizeof(g_offNs));
            }
            g_multiplier = m;
            g_firstNs = s_first[m];
            memcpy(g_offNs, s_off[m], sizeof(g_offNs));
        }
        // The rate of the game changed (30 to 60 fps): what was learnt is a distance within the old frame. It used to be kept
        // if it fitted, 11 ms of a 16.7 ms frame, and took five seconds to come back. Needs proper testing.
        if (s_step[m] == 0 || step * 5 < s_step[m] * 4 || step * 4 > s_step[m] * 5)
        {
            if (s_step[m] > 0)
            {
                g_firstNs = step < s_step[m] ? g_firstNs * step / s_step[m] : step;
                for (int k = 0; k < MaxPos; k++)
                    g_offNs[k] = step < s_step[m] ? std::min<int64_t>(g_offNs[k], 0) : 0;
            }
            s_step[m] = step;
        }
        if (g_firstNs < step || g_firstNs > 2 * step)
        {
            g_firstNs = step;
            for (int k = 0; k < MaxPos; k++)
                g_offNs[k] = 0;
        }
    }

    // On each real frame, before its burst is paced: folds every finished measurement into the offsets.
    inline void Process(int64_t m, int64_t period)
    {
        if (!Active() || m <= 2 || period <= 0)
            return;
        Select(m, period);
        const uint64_t w = g_written.load(std::memory_order_acquire);
        if (w - g_processed > RingSize)
            g_processed = w - RingSize;
        while (g_processed < w)
        {
            Entry& e = g_ring[g_processed % RingSize];
            const int64_t done = e.done.load(std::memory_order_acquire);
            if (done == 0)
                break;
            g_processed++;
            if (e.pos == 0)
            {
                g_curBurst = e.burst;
                g_curRealDone = done;
                const int64_t d0 = NsFromQpc(done - e.anchorQpc);
                if (d0 > -period && d0 < period)
                    g_d0Ns = g_d0Ns == 0 ? d0 : g_d0Ns + (d0 - g_d0Ns) / (g_relearn > 0 ? 2 : 16);
                g_relearn = std::max(0, g_relearn - 1);
                continue;
            }
            if (e.burst != g_curBurst || e.m <= 2 || e.pos >= e.m || e.pos >= MaxPos)
                continue;
            m = e.m; // the burst's own multiplier: with the dynamic multiplier it changes from burst to burst
            Select(m, period);
            const int64_t step = period / m;
            const int64_t rel = NsFromQpc(done - g_curRealDone);
            if (rel <= 0 || rel > 2 * period)
                continue; // a hitch, not a measurement
            const int64_t desired = Desired(e.pos, period, m) - Lead(m, e.pos);
            const int64_t err = rel - desired;
            g_errSumMs[e.pos] += err / 1000000.0;
            g_errCount[e.pos]++;
            // With the offset already pulled in half way, the GPU work itself is what takes that long (6x at 25 fps
            // with the GPU clocked down: 3.3 ms late with the offset at its limit), same thing.
            if (err > 0 && (!e.waited || (e.pos == 1 && g_offNs[1] < -desired / 2)))
            {
                // Presented the moment it was ready and still late: an earlier target cannot help. For the first
                // generated frame, aim later instead and let the rest of the burst share what is left.
                if (e.pos == 1)
                    g_firstNs = std::min(g_firstNs + err / 4, 2 * step);
                continue;
            }
            g_offNs[e.pos] = std::clamp<int64_t>(g_offNs[e.pos] - err / 4, -desired, step / 2);
            // Creep back toward an even burst while the first generated frame has room to spare.
            if (e.pos == 1 && e.waited && err < 0 && g_firstNs > step)
                g_firstNs = std::max(step, g_firstNs - 20000);
        }
    }
} // namespace GpuFb

inline void ResetStats(int64_t nowQpc)
{
    g_gapSumQpc = 0;
    g_gapMinQpc = 0;
    g_gapMaxQpc = 0;
    g_gapCount = 0;
    g_statsDeadline = nowQpc + QpcFromNs(StatsWindowNs);
}

// The burst's spacing only exists on screen if the frames actually arrive
// apart, so report what was measured rather than what was intended. One line
// every few seconds: if `avg` tracks `target` and max stays near it, the
// pacing is real; if max is a multiple of target, frames are still clumping.
inline void ReportStats(int64_t multiplier)
{
    if (g_gapCount <= 0)
        return;

    // The real frame period is here because it decides whether even perfect
    // pacing can be shown: a present rate above the panel's refresh rate
    // cannot be displayed evenly no matter how well the frames are spaced.
    //
    // `refused` is the number that says whether the scheduler was really
    // doing anything. If it equals the call count, every call was a no-op
    // and the wall clock should have been the one pacing.
    // The pairing below is load bearing, and it fails silently: fmt ignores
    // surplus arguments, so an over-supplied call looks fine, but a `{:.2f}`
    // landing on one of the counters throws fmt::format_error at runtime.
    // LOG_INFO has no catch around it (see SysUtils.h) and this runs on the
    // present thread, so that throw unwinds straight out of the hook and the
    // pacing stops for the rest of the session - with nothing in the log to
    // say so, because the line that would have said it is the one throwing.
    // Count the placeholders before touching this. check_reportstats_args.py
    // in _analysis does it, and prints the pairing as compiled.
    XEFG_PACING_LOG("XeFG pacing: {}X, real frame {:.2f} ms ({:.1f} fps), target {:.2f} ms/frame; "
             "gap {:.2f} avg / {:.2f} min / {:.2f} max ms over {} frames; "
             "scheduler {} calls, {} refused, {:.2f} ms avg inside; "
             "deadlines {} calls, {} rebased, {} clamped; render-est {:.2f} ms, fed {:.2f} ms",
             multiplier, g_periodNs / 1000000.0, g_periodNs > 0 ? 1e9 / g_periodNs : 0.0, MsFromQpc(g_intervalQpc),
             MsFromQpc(g_gapSumQpc / g_gapCount), MsFromQpc(g_gapMinQpc), MsFromQpc(g_gapMaxQpc), g_gapCount,
             g_schedCalls, g_schedRefused, g_schedCalls > 0 ? MsFromQpc(g_schedWaitQpc / g_schedCalls) : 0.0, g_tsCalls,
             g_tsRebased, g_tsClamped, g_renderTimeNs / 1000000.0, g_fedFrameTimeMs);
    if (g_phaseErrCount > 0)
        XEFG_PACING_LOG("XeFG pacing: real -> first generated frame off by {:.2f} ms on average over {} bursts, correction {:.2f} ms; "
            "first frame ready after {:.2f} ms, aimed at {:.2f} ms, then {:.2f} ms steps; held {} bursts",
            g_phaseErrSumMs / static_cast<double>(g_phaseErrCount), g_phaseErrCount, g_phaseCorrNs / 1000000.0,
            g_readyLagNs / 1000000.0, g_firstLagNs / 1000000.0, g_genStepNs / 1000000.0, g_phaseHeld);
    if (g_fbHolds > 0)
        XEFG_PACING_LOG("XeFG pacing: late bursts, GPU feedback aims earlier {} times, {} bursts left", std::exchange(g_fbHolds, 0), g_fbHold);
    if (const int64_t released = g_released.exchange(0); released > 0)
        XEFG_PACING_LOG("XeFG pacing: {} generated frames released early, the next real frame was waiting", released);
    g_phaseErrSumMs = 0.0;
    g_phaseErrCount = 0;
    g_phaseHeld = 0;
    if (g_vbCount > 0)
        XEFG_PACING_LOG("XeFG pacing: real frame vblank phase off by {:.2f} ms on average ({:.2f} ms average distance) over {} frames, refresh {:.3f} ms",
            g_vbErrSumMs / static_cast<double>(g_vbCount), g_vbAbsErrSumMs / static_cast<double>(g_vbCount), g_vbCount,
            MsFromQpc(g_vbRefreshQpc));
    g_vbErrSumMs = 0.0;
    g_vbAbsErrSumMs = 0.0;
    g_vbCount = 0;
    if (GpuFb::Active() && GpuFb::g_multiplier > 2)
    {
        std::string line;
        for (int k = 1; k < GpuFb::g_multiplier && k < GpuFb::MaxPos; k++)
        {
            line += fmt::format(" [{}: {:+.2f} ms off target, offset {:+.2f}]", k,
                GpuFb::g_errCount[k] > 0 ? GpuFb::g_errSumMs[k] / static_cast<double>(GpuFb::g_errCount[k]) : 0.0,
                GpuFb::g_offNs[k] / 1000000.0);
            GpuFb::g_errSumMs[k] = 0.0;
            GpuFb::g_errCount[k] = 0;
        }
        XEFG_PACING_LOG("XeFG pacing: GPU feedback, real frame done {:.2f} ms after its slot, first generated frame aimed {:.2f} ms after it;{}",
            GpuFb::g_d0Ns / 1000000.0, GpuFb::g_firstNs / 1000000.0, line);
    }
}

// What the frames actually did, as opposed to what the pacing asked them to
// do. Shared by both pacing paths so the numbers stay comparable between
// builds - the scheduler path is not exempt from being measured.
inline void RecordGap(int64_t endQpc)
{
    if (g_lastPacedQpc != 0)
    {
        const int64_t gap = endQpc - g_lastPacedQpc;

        g_gapSumQpc += gap;

        if (g_gapCount == 0 || gap < g_gapMinQpc)
            g_gapMinQpc = gap;

        if (gap > g_gapMaxQpc)
            g_gapMaxQpc = gap;

        g_gapCount++;
    }

    g_lastPacedQpc = endQpc;

    if (g_statsDeadline == 0)
        ResetStats(endQpc);
    else if (endQpc >= g_statsDeadline)
    {
        ReportStats(g_lastMultiplier);
        ResetStats(endQpc);
    }
}

// Median of the recent real frame periods. A median rather than a mean so
// that one hitch does not stretch the pacing for the next few seconds.
inline void PushPeriod(int64_t ns)
{
    if (ns <= 0)
        return;

    g_samples[g_samplePos] = ns;
    g_samplePos = (g_samplePos + 1) % SampleCount;

    if (g_sampleCount < SampleCount)
        g_sampleCount++;

    // The game got faster (25 -> 60 fps): three samples in a row well under the median replace the history. Waiting
    // for the median kept the burst spread over the old period, which blocked Present, which made the next samples
    // too long again: the emulation ran at 36 to 85% for seconds even when the rate fit the display.
    // Slower (60 -> 30): the same with three equal samples well over it. The median took 0.3 s, with the frames bunched
    // in the first half of the new period and a hole of 23 ms after them. Needs proper testing with irregular games.
    {
        bool faster = g_periodNs > 0 && g_sampleCount >= 3;
        bool slower = faster;
        int64_t last[3] {}, lo = INT64_MAX, hi = 0;
        for (int32_t i = 0; i < 3 && (faster || slower); i++)
        {
            last[i] = g_samples[(g_samplePos + SampleCount - 1 - i) % SampleCount];
            faster = faster && last[i] * 100 < g_periodNs * 85;
            lo = std::min(lo, last[i]);
            hi = std::max(hi, last[i]);
            slower = slower && last[i] * 100 > g_periodNs * 140 && hi * 100 < lo * 115;
        }
        if (faster || slower)
        {
            for (int32_t i = 0; i < 3; i++)
                g_samples[i] = last[2 - i];
            g_sampleCount = 3;
            g_samplePos = 3;
            GpuFb::g_relearn = 12;
        }
    }

    int64_t sorted[SampleCount];
    memcpy(sorted, g_samples, sizeof(int64_t) * g_sampleCount);

    for (int32_t i = 1; i < g_sampleCount; i++)
    {
        int64_t key = sorted[i];
        int32_t j = i - 1;

        while (j >= 0 && sorted[j] > key)
        {
            sorted[j + 1] = sorted[j];
            j--;
        }

        sorted[j + 1] = key;
    }

    g_periodNs = sorted[g_sampleCount / 2];
}

// Burst bookkeeping, shared by both pacing paths: the gap between two burst
// starts is one real frame, and the median of recent ones divided by the
// multiplier is the interval they are both aiming at.
inline void NoteFrame(uint64_t index, uint64_t count, int64_t nowQpc)
{
    if (index > 1)
        return;

    if (g_lastBurstQpc != 0)
        PushPeriod(NsFromQpc(nowQpc - g_lastBurstQpc));

    // The period just measured is taken at the present, so it contains the
    // blocking the pacing itself did. Handing that back to the provider is
    // what locks the real frame rate: it is asked to fill a period that only
    // exists because it was asked to fill it, and the fixed point is
    //
    //     period = renderTime + period * count / (count + 1)
    //
    // so the higher the multiplier, the longer the "real" frame gets. Taking
    // the block back out leaves the part of the frame the game actually got
    // to spend rendering - the quantity the provider means by
    // `frameRenderTime` and sizes the generated interval from.
    //
    // It is an upper bound on that quantity, not an equality: the provider's
    // own wait on the burst's last frame happens inside this window too and
    // is not measured here. Under-reporting would be the dangerous direction
    // (it would ask for a burst shorter than the frames can be produced in),
    // over-reporting only leaves some of the lock in place.
    if (g_periodNs > 0)
    {
        const int64_t blockNs = NsFromQpc(g_burstBlockQpc);

        g_renderTimeNs = g_periodNs > blockNs ? g_periodNs - blockNs : 0;
    }

    g_burstBlockQpc = 0;
    g_lastBurstQpc = nowQpc;
    g_pacedBursts++;

    if (g_periodNs > 0 && g_freq.QuadPart > 0)
        g_intervalQpc = QpcFromNs(g_periodNs / (static_cast<int64_t>(count) + 1));
}

// Milliseconds of frame the game actually got to render, i.e. the measured
// period with this burst's blocking taken back out. Zero until a burst has
// been measured, which is the caller's signal to keep its own fallback.
inline double RenderTimeMs() { return g_renderTimeNs > 0 ? g_renderTimeNs / 1000000.0 : 0.0; }

inline void NoteFedFrameTime(double ms) { g_fedFrameTimeMs = ms; }

// The provider runs this on the swapchain present thread, so the wait has to
// be cheap and must not overshoot by much. Sleep(1) is deliberately avoided:
// its granularity is a full timer tick, which is coarser than the interval
// we are trying to hit.
inline void WaitUntil(int64_t targetQpc)
{
    const int64_t patience = QpcFromNs(2500000); // normal Present time is about 1.1 ms
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    const int64_t yieldBelow = QpcFromNs(200000); // 200 us

    while (now.QuadPart < targetQpc)
    {
        // The next real frame is already waiting for this burst: let it go rather than slow the game down.
        const int64_t app = g_appPresentQpc.load(std::memory_order_relaxed);
        if (app != 0 && now.QuadPart - app > patience)
        {
            g_released.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if ((targetQpc - now.QuadPart) > yieldBelow)
            Sleep(0);
        else
            YieldProcessor();

        QueryPerformanceCounter(&now);
    }
}

// `index` is the frame's position in the burst (0 is the real frame, and the
// loop presents 1..count-1) and `count` is the number of generated frames,
// so a burst delivers count + 1 frames in total.
inline void PaceFrame(uint64_t index, uint64_t count)
{
    const int64_t multiplier = static_cast<int64_t>(count) + 1;

    // 2X is what the provider already schedules correctly, and it is the
    // only setting where this block is bypassed anyway.
    if (multiplier <= 2)
        return;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    NoteFrame(index, count, now.QuadPart);

    if (index <= 1)
    {
        // Nothing to pace against until a whole real frame has been seen.
        if (g_periodNs <= 0 || g_intervalQpc <= 0)
            return;

        g_targetQpc = now.QuadPart + g_intervalQpc;

        if (!g_loggedFirstBurst)
        {
            g_loggedFirstBurst = true;
            XEFG_PACING_LOG("XeFG pacing: {}X, real frame {:.3f} ms -> {:.3f} ms per generated frame", multiplier,
                     g_periodNs / 1000000.0, (g_periodNs / multiplier) / 1000000.0);
        }
    }
    else
    {
        if (g_intervalQpc <= 0)
            return;

        g_targetQpc += g_intervalQpc;
    }

    // If a hitch has already put us a whole frame behind, give up on this
    // burst rather than stalling the present thread trying to catch up.
    const int64_t latest = now.QuadPart + QpcFromNs(g_periodNs);

    if (g_targetQpc > latest)
        g_targetQpc = latest;

    // Hold the wall clock line the provider already worked out for this
    // burst. Nothing else - see the note at the top of the file for why the
    // GPU fence is not consulted here.
    WaitUntil(g_targetQpc);

    g_pacedFrames++;

    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);

    RecordGap(end.QuadPart);
}

// Hands one generated frame to the provider's own scheduler.
//
// The provider calls 0x21EE30 once per burst and only for the frame the
// post-loop site at 0x220462 presents, so at 4X and up the frames the loop
// presents never get a presentation time computed for them at all. This is
// that missing call - one per frame, which is what dashdogy's patch does.
//
// Every argument is in hand here. The provider's own order is snapshot the
// ring first (0x22024B) and schedule later (0x220411), even though the two
// are a whole loop apart, so this keeps the same order.
//
// 2X never reaches here: count is 1, the loop runs 1..0 and does not
// execute, and the caller leaves the last frame to the provider.
inline void ScheduleFrame(void* ctx, uint8_t* burst, uint64_t index)
{
    if (g_schedNative == nullptr || g_ringSnapshot == nullptr)
        return;

    g_ring = reinterpret_cast<uint8_t*>(ctx) + RingOffset;

    // 0x224CF0 writes +0 and +8, and reads nothing back, so a fresh block per
    // call is correct - the provider's own is a reused stack slot, and its
    // median does change from frame to frame.
    alignas(16) uint8_t timing[0x20] {};

    g_ringSnapshot(reinterpret_cast<uint8_t*>(ctx) + RingOffset, timing);

    const uint8_t gate = burst[BurstGateOffset] & 1;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);

    LARGE_INTEGER before;
    QueryPerformanceCounter(&before);

    NoteFrame(index, count, before.QuadPart);

    const bool scheduled = g_schedNative(ctx, burst, gate, timing, static_cast<uint32_t>(index));

    LARGE_INTEGER after;
    QueryPerformanceCounter(&after);

    g_schedCalls++;

    if (!scheduled)
        g_schedRefused++;

    g_schedWaitQpc += after.QuadPart - before.QuadPart;
    g_burstBlockQpc += after.QuadPart - before.QuadPart;

    if (g_schedLogged < SchedLogLimit && index != g_schedLastIndex)
    {
        g_schedLastIndex = index;
        g_schedLogged++;

        // "refused" is the case that matters: the provider's gate said no, so
        // no presentation time was computed and nothing was waited for. It
        // costs almost nothing and is invisible without this word.
        XEFG_PACING_LOG("XeFG pacing: frame {}/{} -> {} in {:.3f} ms "
                 "(ctx+0x340 {} ctx+0x341 {}, ring {} samples, median {})",
                 index, count + 1, scheduled ? "scheduled" : "REFUSED", MsFromQpc(after.QuadPart - before.QuadPart),
                 reinterpret_cast<uint8_t*>(ctx)[SchedLimiterOffset],
                 reinterpret_cast<uint8_t*>(ctx)[SchedEnableOffset], *reinterpret_cast<uint64_t*>(timing),
                 *reinterpret_cast<uint64_t*>(timing + 8));
    }

    RecordGap(after.QuadPart);
}

// The provider's limiter already holds the burst's last frame back under
// these conditions, so we must not hold it back a second time.
inline bool ProviderPacesLastFrame(void* ctx, const uint8_t* burst, uint64_t count)
{
    if (count <= 2)
        return false;

    const auto* ctxBytes = reinterpret_cast<const uint8_t*>(ctx);

    return ctxBytes[LimiterEnabledOffset] != 0 && *reinterpret_cast<const uint32_t*>(burst + BurstLimiterField) == 0;
}

// At the call site the burst struct is at [rbp+0x67], and the loop sets up
// the call as
//
//     arg4 = burst->tag, also the key into the provider's frame ring
//     arg5 = burst + 0x38
//     arg6 = burst->frames + index * 8
//     arg7 = 1
//
// so the burst and the frame's position in it are both recoverable from the
// call's own arguments, without touching a caller register.
//
// `isLast` marks the post-loop present of the burst's final generated frame.
// It carries the same burst in arg5, but arg6 is not a frame array entry and
// arg7 is 0, so the position has to come from the burst instead:
// the loop covers 1..count-1, which leaves exactly count for this one.
inline bool WallPaceOn()
{
    return g_lastMultiplier > 2;
}

// Above 2x, paces every generated frame of the burst on the wall clock, at the lag and step PhaseCorrect worked
// out, from where the real frame should have presented on the vblank grid (VBlankLock), instead of through
// XeFG's own scheduler. The scheduler will not present the first generated frame earlier than about 3.5 ms
// after the real one even when it is ready after 1 ms, so at 5x and 6x (steps of 3.3 / 2.8 ms) the burst came
// out as R, a long gap, then frames 0.15 ms apart. This gives even steps at every multiplier (trace at 6x:
// 2.77 ms between all six presents). Needs proper testing.
inline void WallPace(uint64_t index)
{
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    NoteFrame(index, static_cast<uint64_t>(g_lastMultiplier - 1), start.QuadPart); // measures the real period
    if (g_realQpc == 0 || g_periodNs <= 0)
        return;
    const int64_t step = g_periodNs / g_lastMultiplier;
    const int64_t first = g_firstLagNs > 0 ? g_firstLagNs : step;
    const int64_t gen = g_genStepNs > 0 ? g_genStepNs : step;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const int64_t base = g_anchorQpc != 0 ? g_anchorQpc : g_realQpc;
    int64_t target = base + QpcFromNs(first + static_cast<int64_t>(index - 1) * gen);
    {
        const int64_t app = g_appPresentQpc.load(std::memory_order_relaxed);
        static int64_t s_since = 0, s_score = 0, s_decay = 0;
        if (index == 1)
        {
            if (g_fbHold > 0)
                g_fbHold--;
            s_since++;
            if (++s_decay >= 300)
            {
                s_decay = 0;
                s_score = std::max<int64_t>(0, s_score - 1);
            }
        }
        if (index == static_cast<uint64_t>(g_lastMultiplier - 1) && app != 0 && now.QuadPart - app > QpcFromNs(1000000))
        {
            // Late bursts apart from each other: one hitch (a load, a state) is not an irregular game.
            if (g_fbHold > 0)
                s_score = 4;
            else if (s_since > 30)
                s_score++;
            s_since = s_since > 30 ? 0 : s_since;
            if (s_score >= 4)
            {
                if (g_fbHold == 0)
                    g_fbHolds++;
                g_fbHold = 3600; // about a minute at 60 fps
                s_score = 0;
            }
        }
    }
    if (GpuFb::Active())
        GpuFb::Select(g_lastMultiplier, g_periodNs);
    if (GpuFb::Active() && GpuFb::g_multiplier == g_lastMultiplier && index < static_cast<uint64_t>(GpuFb::MaxPos))
    {
        const int64_t m = g_lastMultiplier;
        target = base + QpcFromNs(GpuFb::g_d0Ns + GpuFb::Desired(static_cast<int64_t>(index), g_periodNs, m) +
                                  GpuFb::g_offNs[index] - GpuFb::Lead(m, static_cast<int64_t>(index)));
        // Keep the burst in order whatever the offsets say.
        if (index > 1)
            target = std::max<int64_t>(target, GpuFb::g_lastTargetQpc + QpcFromNs(200000));
    }
    target = std::min<int64_t>(target, now.QuadPart + QpcFromNs(g_periodNs));
    GpuFb::g_lastTargetQpc = target;
    GpuFb::g_curPos = static_cast<int32_t>(index);
    GpuFb::g_curWaited = target > now.QuadPart + QpcFromNs(100000) ? 1 : 0;
    WaitUntil(target);
    g_pacedFrames++;
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    g_burstBlockQpc += end.QuadPart - start.QuadPart;
    RecordGap(end.QuadPart);
}

inline void TryPace(void* ctx, void* arg5, void* arg6, uint64_t arg7, bool isLast)
{
    if (arg5 == nullptr)
        return;

    // arg7 is 1 for the loop's presents and 0 for the last one; anything
    // else is not a call this hook should be touching.
    //
    // The provider writes only the low byte of that stack slot
    // (`mov byte ptr [rsp+0x30], 1`), and the present itself reads it back
    // as a byte, so the upper seven bytes are leftovers - compare the byte.
    const uint8_t flag = static_cast<uint8_t>(arg7);

    if ((flag == 1) == isLast)
        return;

    auto* burst = reinterpret_cast<uint8_t*>(arg5) - 0x38;
    const uint64_t count = *reinterpret_cast<uint64_t*>(burst + 8);

    // The provider caps the multiplier at 6X, so count = 5 is the ceiling.
    if (count < 1 || count > 5)
        return;

    g_lastMultiplier = static_cast<int64_t>(count) + 1;

    uint64_t index = count;

    if (!isLast)
    {
        auto* frames = *reinterpret_cast<uint8_t**>(burst);

        if (frames == nullptr || reinterpret_cast<uint8_t*>(arg6) < frames)
            return;

        const uint64_t offset = reinterpret_cast<uint8_t*>(arg6) - frames;

        if ((offset % 8) != 0)
            return;

        index = offset / 8;

        // The loop presents frames 1..count-1.
        if (index < 1 || index >= count)
            return;
    }

    // Above 2X the provider only ever schedules the burst's last frame. The
    // ones the loop presents are the ones nobody stamps, and they are
    // exactly what this hook sees, so hand them over. The last frame is left
    // alone: the provider's own call at 0x220411 is already doing it, and
    // doing it twice would put two timestamps on one frame.
    // But the scheduler can be off. Its gate is `ctx[0x340] == 0 &&
    // ctx[0x341] != 0`, and 0x340 is the limiter's own byte - when the
    // limiter owns the pacing the scheduler is deliberately dormant and
    // every call into it is a silent no-op. Ask the same two bytes first; if
    // it would refuse, the wall clock paces instead of us paying for nothing.
    if (WallPaceOn())
    {
        WallPace(index);
        return;
    }

    if (g_schedNative != nullptr && SchedulerUsable(ctx))
    {
        if (!isLast)
            ScheduleFrame(ctx, burst, index);

        return;
    }

    // Wall clock. The provider holds the last frame back under its own
    // conditions, so do not wait on that one twice.
    if (isLast && ProviderPacesLastFrame(ctx, burst, count))
        return;

    PaceFrame(index, count);
}

// Keeps the first generated frame of every burst one display step (real period / multiplier) after the real
// frame before it; the rest of the burst follows at the same step (TsDetour). Runs right before each present,
// after any pacing wait, so the times are the real present times. A slow integrator (1/8 of the error per
// VRR displays.
//
// At 5x and 6x one step (3.3 / 2.8 ms at 60 fps) is shorter than XeFG needs to have the first generated frame
// ready after the real one (measured about 3.5 ms). Aiming at the step then winds the integrator up to its
// clamp and every later deadline lands in the past, so the burst clumps (0.15 ms gaps, only 120 of 180 Hz
// shown). So the first frame aims at max(step, ready lag + margin) and the remaining frames share what is left
// of the real frame evenly; and while the first frame is not ready by its target the integrator holds.
// `entryQpc` is when the present reached the hook, before any pacing wait: that is when the frame was ready.
inline void PhaseCorrect(uint8_t* caller, int64_t entryQpc)
{
    if (g_lastMultiplier <= 2 || g_periodNs <= 0)
    {
        g_genStepNs = 0;
        return;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (caller == g_base + RealFrameCallerRva)
    {
        g_realQpc = now.QuadPart;
        g_realSeen = true;
        return;
    }
    if (caller != g_base + PacedCallerRva && caller != g_base + LastFrameCallerRva)
        return;
    if (!g_realSeen)
        return; // not the first generated frame after a real one
    g_realSeen = false;
    const int64_t step = g_periodNs / g_lastMultiplier;
    const int64_t gap = NsFromQpc(now.QuadPart - g_realQpc);
    if (gap <= 0 || gap > g_periodNs)
        return; // a hitch: not a measurement
    const int64_t ready = NsFromQpc(entryQpc - g_realQpc);
    if (ready > 0 && ready < g_periodNs)
    {
        // Rises fast, falls slowly: a target the frame sometimes misses is worse than a slightly late one.
        if (g_readyLagNs == 0)
            g_readyLagNs = ready;
        else if (ready > g_readyLagNs)
            g_readyLagNs += (ready - g_readyLagNs) / 4;
        else
            g_readyLagNs -= (g_readyLagNs - ready) / 64;
    }
    constexpr int64_t ReadyMarginNs = 300000; // 0.3 ms
    // Never more than two steps, so the rest of the burst keeps at least half a step between frames.
    g_firstLagNs = std::clamp<int64_t>(g_readyLagNs + ReadyMarginNs, step, 2 * step);
    g_genStepNs = (g_periodNs - g_firstLagNs) / (g_lastMultiplier - 1);
    const int64_t err = gap - g_firstLagNs;
    if (err > 0 && ready > g_firstLagNs)
    {
        // Late because it was not ready, not because of its deadline: pulling the deadlines earlier cannot help.
        g_phaseHeld++;
        g_phaseErrSumMs += err / 1000000.0;
        g_phaseErrCount++;
        return;
    }
    g_phaseErrSumMs += err / 1000000.0;
    g_phaseErrCount++;
    g_phaseCorrNs = std::clamp<int64_t>(g_phaseCorrNs - err / 8, -g_periodNs / 2, g_periodNs / 2);
}

// Locks the real frame's present to a fixed phase inside the display's refresh interval, so the whole burst
// (which PhaseCorrect keeps at even steps after it) lands between vblanks instead of next to one. Without it the
// phase is whatever the emulator's limiter happened to start at, and since 60 fps and 180 Hz are almost locked it
// stays there for minutes: next to a vblank, present jitter makes the compositor drop frames (measured 8 to 298
// drops in 8 s depending on the run). It never waits here - blocking this present is what made the bursts stale -
// it nudges the frame limiter instead (VMManager::Internal::NudgeFrameLimiter), a small fraction of the error per
// frame, so the emulator drifts onto the phase. Vblank times come from DWM.
// BestPhaseQpc).
// Needs proper testing on multi-monitor setups (DWM reports one clock) and VRR displays.
// Where in the refresh interval the real frame should present so that no present of the burst sits next to a
// vblank: the burst's presents fall at phase + k * step / refresh, and this maximises the smallest distance of any
// of them from the interval's edges. 3x at 60 fps on 180 Hz gives 50%, 6x 25%, 4x 12.5%, 5x 10%.
inline int64_t BestPhaseQpc(int64_t refreshQpc)
{
    static int64_t s_m = 0, s_period = 0, s_refresh = 0, s_best = 0;
    const int64_t m = g_lastMultiplier;
    if (m == s_m && std::abs(g_periodNs - s_period) < 50000 && refreshQpc == s_refresh)
        return s_best;
    s_m = m;
    s_period = g_periodNs;
    s_refresh = refreshQpc;
    const double ratio = static_cast<double>(QpcFromNs(g_periodNs / m)) / static_cast<double>(refreshQpc);
    double best = 0.5, bestMargin = -1.0;
    for (int i = 0; i < 200; i++)
    {
        const double p = i / 200.0;
        double margin = 1.0;
        for (int64_t k = 0; k < m; k++)
        {
            double ph = p + k * ratio;
            ph -= static_cast<int64_t>(ph);
            margin = std::min(margin, std::min(ph, 1.0 - ph));
        }
        if (margin > bestMargin + 1e-9)
            bestMargin = margin, best = p;
    }
    // When a burst step is a whole number of refreshes (2 or more, e.g. 3x at 30 fps on 180 Hz) every present sits
    // at the same phase and the margin above is the same for any of them, so the choice only matters for the
    // first generated frame, which finishes about two refreshes after the real one (it waits for the next real
    // frame). PresentMon sweep at 3x / 30 fps: at 50% it missed its refresh 2 times in 3 (cadence 3-2-1), at 10,
    // 30, 70 and 90% it showed 2-2-2 in 94-98% of frames. So aim at 30% there. Needs proper testing on other
    // GPUs, where that readiness may differ.
    const double nearest = static_cast<double>(static_cast<int64_t>(ratio + 0.5));
    if (nearest >= 2.0 && std::abs(ratio - nearest) < 0.05)
        best = 0.3;
    s_best = static_cast<int64_t>(best * refreshQpc);
    return s_best;
}

inline void VBlankLock(int64_t nowQpc)
{
    using GetTimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const GetTimingFn s_get = [] {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        return dwm ? reinterpret_cast<GetTimingFn>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) : nullptr;
    }();
    g_anchorQpc = 0;
    // At the top of the VRR range every present waits for the panel, which is never exactly as fast as its nominal
    // rate: the present queue fills and stays full (PresentMon, 60 x 3 on 180 Hz: 15.3 ms from present to screen,
    // Present blocked 300 ms/s, the burst clumped behind it) and DWM's vblank clock does not describe the panel.
    // So the emulator runs slightly slow (3/1000 of the frame), the usual cap
    // under the refresh rate with G-Sync. Needs proper testing on other displays.
    if ((g_ceiling || g_fixedFullscreen) && g_nudgeFrameLimiter && g_lastMultiplier >= 2 && g_periodNs > 0)
    {
        constexpr int s_trim = 3;
        // A queue that is already full (after a multiplier change, a state load, a hitch) takes the trim more than
        // 10 seconds to empty, with stale generated frames all along. Then run 0.8 ms per frame slow until Present
        // stops blocking (baseline about 1.1 ms). At most 1.5 s at a time, every 10 s: where Present blocks for
        // another reason, slowing down does not help.
        static bool s_drain = false;
        static int64_t s_drainStart = 0;
        constexpr double s_nativeFull = 2.0;
        if (!s_drain && g_blockMs > 3.0 && g_nativeMs > s_nativeFull && (s_drainStart == 0 || nowQpc - s_drainStart > QpcFromNs(10000000000LL)))
        {
            s_drain = true;
            s_drainStart = nowQpc;
        }
        else if (s_drain && (g_blockMs < 1.8 || g_nativeMs < s_nativeFull * 0.7 || nowQpc - s_drainStart > QpcFromNs(1500000000LL)))
        {
            s_drain = false;
            XEFG_PACING_LOG("XeFG pacing: present queue drained for {:.0f} ms, Present now blocks {:.1f} ms per frame, native {:.1f} ms",
                MsFromQpc(nowQpc - s_drainStart), g_blockMs, g_nativeMs);
            if (g_blockMs < 1.8)
                s_drainStart = 0; // it worked: no need to wait before the next time
        }
        if (s_drain || g_ceiling)
        {
            g_nudgeFrameLimiter(s_drain ? 800000 : g_periodNs * s_trim / 1000);
            return;
        }
    }
    if (g_vrr || g_fractional || !s_get || !g_nudgeFrameLimiter || g_lastMultiplier <= 2 || g_periodNs <= 0)
        return;
    DWM_TIMING_INFO ti {};
    ti.cbSize = sizeof(ti);
    if (FAILED(s_get(nullptr, &ti)) || ti.qpcRefreshPeriod == 0 || ti.qpcVBlank == 0)
        return;
    const int64_t refresh = static_cast<int64_t>(ti.qpcRefreshPeriod);
    // Only a game frame that lasts a whole number of refreshes has a phase to lock: at 50 fps on 180 Hz (3.6 refreshes) it
    // is another one every frame, and chasing it moved the generated frames by up to 1.4 ms. Needs proper testing.
    {
        const double refreshes = static_cast<double>(QpcFromNs(g_periodNs)) / static_cast<double>(refresh);
        const double off = refreshes - static_cast<double>(static_cast<int64_t>(refreshes + 0.5));
        if (std::abs(off) > 0.1)
            return;
    }
    g_vbRefreshQpc = refresh;
    int64_t phase = (nowQpc - static_cast<int64_t>(ti.qpcVBlank)) % refresh;
    if (phase < 0)
        phase += refresh;
    const int64_t target = BestPhaseQpc(refresh);
    int64_t err = phase - target;
    if (err > refresh / 2)
        err -= refresh;
    else if (err < -refresh / 2)
        err += refresh;
    const int64_t errNs = NsFromQpc(err);
    // Off by more than a quarter interval means the lock is still pulling in: use the real present then.
    g_anchorQpc = std::abs(err) < refresh / 4 ? nowQpc - err : nowQpc;
    g_vbErrSumMs += errNs / 1000000.0;
    g_vbAbsErrSumMs += std::abs(errNs) / 1000000.0;
    g_vbCount++;
    // Late (positive) -> start the next emulated frame earlier. 1/8 of the error per frame: present jitter is
    // a couple of ms, this averages it out while still pulling in within a second or two.
    g_nudgeFrameLimiter(-errNs / 8);
}

inline int64_t Detour(void* ctx, uint32_t a2, uint32_t a3, uint64_t a4, void* arg5, void* arg6, uint64_t arg7)
{
    LARGE_INTEGER entry;
    QueryPerformanceCounter(&entry);
    if (g_enabled)
    {
        auto* caller = reinterpret_cast<uint8_t*>(_ReturnAddress());

        if (caller == g_base + PacedCallerRva)
            TryPace(ctx, arg5, arg6, arg7, false);
        else if (caller == g_base + LastFrameCallerRva)
            TryPace(ctx, arg5, arg6, arg7, true);
    }

    if (g_enabled)
    {
        auto* caller = reinterpret_cast<uint8_t*>(_ReturnAddress());
        PhaseCorrect(caller, entry.QuadPart);
        if (caller == g_base + RealFrameCallerRva)
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            VBlankLock(now.QuadPart);
            if (WallPaceOn())
            {
                GpuFb::Process(g_lastMultiplier, g_periodNs);
                GpuFb::g_burst++;
            }
        }
    }
    LARGE_INTEGER presentQpc;
    QueryPerformanceCounter(&presentQpc);
    if (reinterpret_cast<uint8_t*>(_ReturnAddress()) == g_base + RealFrameCallerRva)
        g_burstOpen.store(true, std::memory_order_release);
    const int64_t result = g_native(ctx, a2, a3, a4, arg5, arg6, arg7);
    {
        static int64_t s_burst = 0;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        s_burst += t.QuadPart - presentQpc.QuadPart;
        if (reinterpret_cast<uint8_t*>(_ReturnAddress()) == g_base + LastFrameCallerRva)
        {
            g_nativeMs += (std::min(MsFromQpc(s_burst), 50.0) - g_nativeMs) * 0.2;
            s_burst = 0;
        }
    }
    if (reinterpret_cast<uint8_t*>(_ReturnAddress()) == g_base + LastFrameCallerRva)
        g_burstOpen.store(false, std::memory_order_release);
    if (g_enabled && GpuFb::Active() && WallPaceOn())
    {
        auto* caller = reinterpret_cast<uint8_t*>(_ReturnAddress());
        if (caller == g_base + RealFrameCallerRva)
            GpuFb::Record(0, 0, presentQpc.QuadPart, g_anchorQpc != 0 ? g_anchorQpc : presentQpc.QuadPart);
        else if ((caller == g_base + PacedCallerRva || caller == g_base + LastFrameCallerRva) && GpuFb::g_curPos > 0)
            GpuFb::Record(GpuFb::g_curPos, GpuFb::g_curWaited, presentQpc.QuadPart, 0);
        if (caller != g_base + RealFrameCallerRva)
            GpuFb::g_curPos = -1;
    }
    return result;
}

// The provider's own call for the burst's last frame still enters through
// this thunk, so it has to keep working. Nothing to add: go on through.
inline bool SchedForwarder(void* ctx, void* burst, uint8_t gate, void* timing, uint32_t index)
{
    if (WallPaceOn())
        return false; // WallPace times the last frame too
    return g_schedNative != nullptr && g_schedNative(ctx, burst, gate, timing, index);
}

// The provider's deadline is `base + min(step, clamped) - recv`, and both of
// the faults in it are faults of that one expression. Rather than reproduce
// the expression, the out pointer is rewritten:
//
//   * the part the min() clamped away is added back, which leaves the first
//     frame of a burst - the only one whose `base` is real - anchored at
//     `base + index * median / (count + 1)`, the spacing it should have had;
//   * every later frame of the burst is then stepped from that anchor rather
//     than from the native result, so the stale `base` can no longer matter.
//
// The native is still called and its return value still passed back. Its only
// effects are two ring reads, so calling it is not required, but keeping it
// means the caller's contract does not differ between the two paths.
inline void* TsDetour(void* a1, int64_t* out, void* lookup, void* timing, uint32_t index, uint32_t countPlus1)
{
    void* const result = g_tsNative(a1, out, lookup, timing, index, countPlus1);

    // index 0 is the real frame and never reaches the provider's tail; the
    // provider caps the multiplier at 6X, so index 5 is the ceiling.
    if (out == nullptr || timing == nullptr || index == 0 || index > 5 || countPlus1 < 2)
        return result;

    const int64_t median = *reinterpret_cast<const int64_t*>(reinterpret_cast<const uint8_t*>(timing) + 8);
    const int64_t unit = median / static_cast<int64_t>(countPlus1);

    if (unit <= 0)
        return result;

    g_tsCalls++;

    // A burst begins at index 1. The other two clauses catch anything that
    // does not look like a fresh burst - a first call that is not index 1,
    // a multiplier change, a repeated index - and re-anchor instead of
    // stepping from a stale schedule.
    const bool fresh = index == 1 || index <= g_lastTsIndex || countPlus1 != g_lastTsCountPlus1;

    if (fresh)
    {
        // How much the min() removed, recomputed the way the provider does
        // it: f clamped, scaled to nanoseconds, truncated, divided.
        int64_t nativeUnit = unit;

        if (g_ring != nullptr)
        {
            float f = *reinterpret_cast<const float*>(g_ring + RingMeasuredOffset);

            if (!(f >= 0.125f) || f > 500.0f)
                f = 500.0f;

            const int64_t fNs = static_cast<int64_t>(f * 1000000.0f);
            const int64_t clampedUnit = fNs / static_cast<int64_t>(countPlus1);

            if (clampedUnit < nativeUnit)
            {
                nativeUnit = clampedUnit;
                g_tsClamped++;
            }
        }

        g_nextDeadlineNs = *out + static_cast<int64_t>(index) * (unit - nativeUnit);
        // PhaseCorrect may space the rest of the burst tighter than unit when the first frame cannot be on time.
        g_burstStepNs = g_genStepNs > 0 ? g_genStepNs : unit;
        g_tsRebased++;
    }
    else
    {
        g_nextDeadlineNs += g_burstStepNs;
    }

    g_lastTsIndex = index;
    g_lastTsCountPlus1 = countPlus1;

    *out = g_nextDeadlineNs + g_phaseCorrNs;

    return result;
}

inline bool WriteVerified(uint8_t* dst, const uint8_t* bytes, uint32_t size)
{
    DWORD oldProtect = 0;

    if (!VirtualProtect(dst, size, PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;

    memcpy(dst, bytes, size);
    FlushInstructionCache(GetCurrentProcess(), dst, size);

    DWORD ignored = 0;
    VirtualProtect(dst, size, oldProtect, &ignored);

    return memcmp(dst, bytes, size) == 0;
}

// Redirects one 16 byte thunk slot to `detour` and reports the provider
// function it used to reach. Every entry of the table has the same shape -
// a 5 byte E9 rel32 and 11 bytes of int3 - so a 14 byte `jmp qword ptr
// [rip+0]` fits it exactly, with no instruction to relocate and no code
// cave. Verified before writing: the slot must still hold what we expect.
inline bool HookThunk(uint8_t* base, uint32_t rva, uint32_t targetRva, const uint8_t* expected, void* detour,
                      void** nativeOut)
{
    uint8_t* thunk = base + rva;

    if (memcmp(thunk, expected, PresentThunkSize) != 0)
    {
        XEFG_PACING_LOG("XeFG pacing: thunk at {:#x} has unexpected bytes, not hooking", rva);
        return false;
    }

    uint8_t replacement[PresentThunkSize] = {
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
    };

    // The rel32 is zero, so the jmp reads the 8 byte absolute address
    // immediately after it.
    auto target = reinterpret_cast<uint64_t>(detour);
    memcpy(replacement + 6, &target, sizeof(target));

    if (!WriteVerified(thunk, replacement, PresentThunkSize))
    {
        XEFG_PACING_LOG("XeFG pacing: failed to write the thunk at {:#x}", rva);
        return false;
    }

    *nativeOut = base + targetRva;

    return true;
}

// Redirects the present thunk at 0x25C0 through Detour. Safe to call more
// than once, and a failure just leaves the provider presenting the way it
// always did.
inline bool g_hookedPresent = false;
inline bool g_hookedSched = false;
inline bool g_hookedTs = false;

inline bool Install(uint8_t* base)
{
    if (g_enabled)
        return true;

    if (base == nullptr)
        return false;

    QueryPerformanceFrequency(&g_freq);

    if (g_freq.QuadPart <= 0)
    {
        XEFG_PACING_LOG("XeFG pacing: no performance counter, not hooking");
        return false;
    }

    g_base = base;
    g_lastBurstQpc = 0;
    g_periodNs = 0;
    g_intervalQpc = 0;
    g_targetQpc = 0;
    g_sampleCount = 0;
    g_samplePos = 0;
    g_pacedFrames = 0;
    g_pacedBursts = 0;
    g_loggedFirstBurst = false;
    g_lastPacedQpc = 0;
    g_schedLogged = 0;
    g_schedLastIndex = ~0ull;
    g_schedCalls = 0;
    g_schedRefused = 0;
    g_schedWaitQpc = 0;
    g_lastMultiplier = 0;
    g_burstBlockQpc = 0;
    g_renderTimeNs = 0;
    g_fedFrameTimeMs = 0.0;
    g_ring = nullptr;
    g_nextDeadlineNs = 0;
    g_burstStepNs = 0;
    g_readyLagNs = 0;
    g_firstLagNs = 0;
    g_genStepNs = 0;
    g_phaseCorrNs = 0;
    g_lastTsIndex = 0;
    g_lastTsCountPlus1 = 0;
    g_tsCalls = 0;
    g_tsRebased = 0;
    g_tsClamped = 0;
    ResetStats(0);

    void* native = nullptr;

    if (!HookThunk(base, PresentThunkRva, NativePresentRva, PresentThunkExpected, &Detour, &native))
        return false;
    g_hookedPresent = true;

    g_native = reinterpret_cast<PresentFn>(native);
    g_ringSnapshot = reinterpret_cast<RingSnapshotFn>(base + RingSnapshotFnRva);

    g_enabled = true;

    XEFG_PACING_LOG("XeFG pacing: generated frames are paced above 2X (thunk {:#x} -> {:#x})", PresentThunkRva,
             reinterpret_cast<uint64_t>(&Detour));

    // The scheduler is reached through its thunk rather than called at
    // 0x21EE30 directly, so that the provider's own call for the burst's
    // last frame flows through the same path. If the thunk is not what it
    // should be, the pacing falls back to the wall clock - non-fatal.
    //
    // The native pointer is set from the RVA before the thunk is written,
    // so that the forwarder can never observe the thunk live and the
    // pointer still null.
    g_schedNative = reinterpret_cast<SchedFn>(base + SchedFnRva);

    if ((g_hookedSched = HookThunk(base, SchedThunkRva, SchedFnRva, SchedThunkExpected, &SchedForwarder, &native)))
        XEFG_PACING_LOG("XeFG pacing: scheduling every generated frame through the provider's own scheduler "
                 "(thunk {:#x})",
                 SchedThunkRva);
    else
    {
        g_schedNative = nullptr;
        XEFG_PACING_LOG("XeFG pacing: no scheduler, falling back to the wall clock");
    }

    // Last, because it is the one that changes the arithmetic rather than
    // the calls: without a scheduler there is nothing computing deadlines to
    // correct, so this is only worth arming if the scheduler is live.
    g_tsNative = reinterpret_cast<TimestampFn>(base + TimestampFnRva);

    if (g_schedNative != nullptr &&
        (g_hookedTs = HookThunk(base, TimestampThunkRva, TimestampFnRva, TimestampThunkExpected, &TsDetour, &native)))
        XEFG_PACING_LOG("XeFG pacing: deadlines come from the burst's own frame interval (thunk {:#x})", TimestampThunkRva);
    else
        g_tsNative = nullptr;

    return true;
}

// fg-exp: at 2x nothing is paced, the hook only tells when a burst starts and ends (XeFGWaitForBurst).
inline void InstallObserver(uint8_t* base)
{
    if (g_hookedPresent || base == nullptr)
        return;
    QueryPerformanceFrequency(&g_freq);
    g_base = base;
    g_native = reinterpret_cast<PresentFn>(base + NativePresentRva);
    g_lastMultiplier = 0;
    void* native = nullptr;
    g_hookedPresent = HookThunk(base, PresentThunkRva, NativePresentRva, PresentThunkExpected, &Detour, &native);
    XEFG_PACING_LOG("XeFG pacing: 2x, watching the presents: {}", g_hookedPresent);
}

// fg-exp: puts the provider's original thunks back (2x, or before the library is patched again).
// Only call while no XeFG context is presenting.
inline void Uninstall()
{
    if (g_base == nullptr)
        return;

    if (g_hookedTs)
        WriteVerified(g_base + TimestampThunkRva, TimestampThunkExpected, PresentThunkSize);
    if (g_hookedSched)
        WriteVerified(g_base + SchedThunkRva, SchedThunkExpected, PresentThunkSize);
    if (g_hookedPresent)
        WriteVerified(g_base + PresentThunkRva, PresentThunkExpected, PresentThunkSize);

    if (g_hookedPresent || g_hookedSched || g_hookedTs)
        XEFG_PACING_LOG("XeFG pacing: thunks restored");

    g_burstOpen.store(false, std::memory_order_release);
    g_hookedPresent = g_hookedSched = g_hookedTs = false;
    g_enabled = false;
    g_tsNative = nullptr;
    g_schedNative = nullptr;
}
} // namespace XeFGPacing
