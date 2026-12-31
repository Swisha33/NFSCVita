// Direct calls into the Direct3D 9 device and the D3DX effects, their capture and replay, their deferral
// (d3d9_native.h), and the guest entries of the bridged device methods.

#include <winapi/d3d9_native.h>
#include <winapi/d3d9_internal.h>
#include <lib/memmap.h>
#include <platform/perthread.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/sync.h>
#include <platform/timeline.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <recomp.h>

namespace win32 { namespace d3d9 { namespace bridge
{

bool g_deferPending = false;
bool g_sideWindow = false;
reg32 g_deferOwnerFs = 0;
reg32 g_deferAliasFs[2] = {0, 0};
int g_deferAliasThread[2] = {0, 0};
GateHook g_gateHook = nullptr;

namespace
{

// Per thread: calls of other threads during a capture run and are not recorded. pf::PerThread, not thread_local
// (shared between threads here, include/platform/perthread.h); read only behind s_anyCapture.
struct CaptureThread
{
    Capture* capture;
    uint32_t paused;
};
pf::PerThread<CaptureThread> s_captureThreads;
// Set by the first begin(): until then no thread captures, and the checks skip the emulated TLS reads
// (__emutls_get_address per access, on every bridge call).
bool s_anyCapture = false;
WinApplication* s_app = nullptr;
MemMap* s_calloutMemory = nullptr;
reg32 s_calloutTargets[CalloutCount] = {};

const char* const s_methodNames[MethodCount] = {
    "SetTransform", "SetMaterial", "SetLight", "LightEnable", "SetRenderState", "SetTexture",
    "SetVertexDeclaration", "SetStreamSource", "SetIndices", "DrawIndexedPrimitive", "DrawPrimitiveUP",
    "Effect::SetInt", "Effect::SetFloat", "Effect::SetVector", "Effect::SetVectorArray",
    "Effect::SetMatrix", "Effect::SetMatrixArray", "Effect::SetTexture", "Effect::Begin", "Effect::Pass",
    "Effect::End", "guest call",
};

inline Device* device(reg32 guest)
{
    return static_cast<Device*>(lookup(guest));
}

inline uint32_t bits(float value)
{
    uint32_t r;
    memcpy(&r, &value, 4);
    return r;
}

inline float asFloat(uint32_t value)
{
    float f;
    memcpy(&f, &value, 4);
    return f;
}

// One call under a capture: its words are appended (record) or collected and compared with the next recorded call
// (replay).
class Record
{
public:
    explicit Record(uint8_t method) : m_capture(*s_captureThreads.get().capture), m_method(method)
    {
        if (m_capture.mode == Capture::Record)
        {
            m_call.first = uint32_t(m_capture.words.size());
            m_call.count = 0;
            m_call.method = method;
            m_call.result = D3D_OK;
            m_call.output = 0;
            m_call.cpu = 0;
        }
    }

    void word(uint32_t value)
    {
        if (m_capture.mode == Capture::Record)
            m_capture.words.push_back(value);
        else
            m_words.push_back(value);
    }
    void floats(const float* values, uint32_t count)
    {
        word(values ? 1 : 0);
        if (!values)
            return;
        for (uint32_t i = 0; i < count; ++i)
            word(bits(values[i]));
    }
    void dwords(const DWORD* values, uint32_t count)
    {
        word(values ? 1 : 0);
        if (!values)
            return;
        for (uint32_t i = 0; i < count; ++i)
            word(values[i]);
    }
    // count bytes as words, the last one padded with zero bytes.
    void bytes(const void* data, uint32_t count)
    {
        word(data ? 1 : 0);
        if (!data)
            return;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (uint32_t i = 0; i < count; i += 4)
        {
            uint32_t w = 0;
            memcpy(&w, p + i, count - i < 4 ? count - i : 4);
            word(w);
        }
    }

    bool replaying() const { return m_capture.mode == Capture::Replay; }

    // Replay: compares with the next recorded call and returns it, or null after a difference.
    const Capture::Call* replay()
    {
        Capture& c = m_capture;
        const uint32_t index = c.replayed++;
        if (c.differs)
            return nullptr;
        if (c.next >= c.calls.size())
        {
            fail(index, MethodCount, 0, 0, 0);
            return nullptr;
        }
        const Capture::Call& call = c.calls[c.next++];
        if (call.method != m_method)
        {
            fail(index, call.method, 0, 0, 0);
            return nullptr;
        }
        const uint32_t n = call.count > m_words.size() ? call.count : uint32_t(m_words.size());
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t expected = i < call.count ? c.words[call.first + i] : 0;
            const uint32_t got = i < m_words.size() ? m_words[i] : 0;
            if (i >= call.count || i >= m_words.size() || expected != got)
            {
                fail(index, call.method, i, expected, got);
                return nullptr;
            }
        }
        return &call;
    }

    // Record: the call ran with this result.
    Capture::Call& done(HRESULT result)
    {
        Capture& c = m_capture;
        m_call.count = uint32_t(c.words.size()) - m_call.first;
        m_call.result = result;
        c.calls.push_back(m_call);
        return c.calls.back();
    }

private:
    void fail(uint32_t index, uint8_t expected, uint32_t wordIndex, uint32_t expectedWord, uint32_t gotWord)
    {
        Capture& c = m_capture;
        c.differs = true;
        c.differingCall = index;
        c.expected = expected;
        c.got = m_method;
        c.differingWord = wordIndex;
        c.expectedWord = expectedWord;
        c.gotWord = gotWord;
    }

    Capture& m_capture;
    uint8_t m_method;
    Capture::Call m_call;
    std::vector<uint32_t> m_words;
};

inline bool active()
{
    return s_anyCapture && s_captureThreads.get().capture && !s_captureThreads.get().paused;
}

// Guest call: the registers it starts with.
void guestCallWords(Record& r, reg32 address, const x86::CPU& cpu)
{
    r.word(address);
    r.word(cpu.eax);
    r.word(cpu.ecx);
    r.word(cpu.edx);
    r.word(cpu.ebx);
    r.word(cpu.esp);
    r.word(cpu.ebp);
    r.word(cpu.esi);
    r.word(cpu.edi);
    r.word(cpu.fpu.count);
}

void runGuest(WinApplication* app, x86::CPU& cpu, reg32 address)
{
    Record r(MethodGuestCall);
    guestCallWords(r, address, cpu);
    if (r.replaying())
    {
        const Capture::Call* call = r.replay();
        if (call)
            cpu = s_captureThreads.get().capture->cpus[call->cpu];
        else
            cpu.esp += 4;
        return;
    }
    ++s_captureThreads.get().paused;
    app->dynamic_call(address, cpu);
    --s_captureThreads.get().paused;
    Capture::Call& call = r.done(D3D_OK);
    call.cpu = uint32_t(s_captureThreads.get().capture->cpus.size());
    s_captureThreads.get().capture->cpus.push_back(cpu);
}

void callout(WinApplication* app, x86::CPU& cpu, uint32_t index)
{
    const reg32 target = s_calloutTargets[index];
    if (active())
        runGuest(app, cpu, target);
    else
        app->dynamic_call(target, cpu);
}

template< uint32_t I >
void calloutAt(WinApplication* app, x86::CPU& cpu)
{
    callout(app, cpu, I);
}

const MethodPtr s_calloutMethods[] = {
    &calloutAt<0>, &calloutAt<1>, &calloutAt<2>, &calloutAt<3>, &calloutAt<4>, &calloutAt<5>, &calloutAt<6>,
    &calloutAt<7>, &calloutAt<8>, &calloutAt<9>, &calloutAt<10>, &calloutAt<11>, &calloutAt<12>, &calloutAt<13>,
    &calloutAt<14>, &calloutAt<15>,
};
static_assert(sizeof(s_calloutMethods) / sizeof(s_calloutMethods[0]) == CalloutCount, "one method per callout");

// Vertices of a draw of count primitives.
uint32_t primitiveVertices(DWORD type, UINT count)
{
    switch (type)
    {
    case 4:  return count * 3;
    case 5:
    case 6:  return count + 2;
    default: return 0;
    }
}

// ---- Deferral ----

// Queue records: a header word (operation in bits 0-7, payload words above) and the payload, whose last word is the
// result the call returned to its caller. Operations are the capture methods and these.
enum : uint8_t
{
    OpSetTextureStageState = MethodCount,
    OpSetSamplerState,
    OpSetMatrixProduct,     // effect, handle, count, FPSCR, count matrices
    OpSetViewport,
    OpSetFVF,
    OpClear,                // device, count, flags, colour, z, stencil, rects flag, rects
    OpSetRenderTarget,
    OpSetDepthStencilSurface,
    OpDrawFrameVertices,    // device, type, minimum index, vertices, start index, count, bytes, data
    OpPresent,              // device, source and destination rectangle flags
    OpPassDraw,             // effect, pass, then the DrawIndexedPrimitive words
    OpCalls,                // CallGroup entries
    OpFpscr,                // the FPSCR the following calls run with
    OpGuestCall,            // method, self, argument count | blob argument << 8 | blob words << 16, arguments, blob
    OpBufferData,           // buffer, offset, bytes, lock flags, data (a private lock's Unlock)
    OpDrawPrimitive,        // device, type, start vertex, count
    OpWrap,                 // the next record is at the start of the ring
    OpCount
};
static_assert(uint32_t(OpCount) <= uint32_t(DeferOpCount),"DeferStats has a slot per operation");

const uint32_t QueueWords = 1u << 18;           // 1 MiB ring
const uint32_t QueueMask = QueueWords - 1;
const uint32_t MaxRecordWords = QueueWords / 8; // larger calls run at once
const uint32_t MaxArrayFloats = 1024;
// The queue thread makes its progress visible every this many records.
const uint32_t ReadPublishMask = 255;
// The queue thread spins this long for more calls before it sleeps; a drain spins this long before it sleeps.
const uint32_t IdleSpinUs = 10;
const uint32_t WaitSpinUs = 50;
const uint32_t SpinClockMask = 15;
const HRESULT NotReturned = HRESULT(0xffffffffu);   // result word of a call whose caller got no checked result
// Draws queued between two publications of the written records.
const uint32_t PublishDraws = 8;
const uint32_t ResultLogLimit = 10;     // mismatches logged
const uint32_t ErrorLogLimit = 3;       // calls logged per operation whose result is not D3D_OK
const uint32_t LoggedWords = 6;
// Guest flush jobs (OpGuestCall, Carbon's flush_offload) run translated guest code on the queue thread's stack.
const uint32_t QueueStack = 256 * 1024;

const char* opName(uint32_t op)
{
    switch (op)
    {
    case OpSetTextureStageState: return "SetTextureStageState";
    case OpSetSamplerState:      return "SetSamplerState";
    case OpSetMatrixProduct:     return "Effect::SetMatrix (product)";
    case OpSetViewport:          return "SetViewport";
    case OpSetFVF:               return "SetFVF";
    case OpClear:                return "Clear";
    case OpSetRenderTarget:      return "SetRenderTarget";
    case OpSetDepthStencilSurface: return "SetDepthStencilSurface";
    case OpDrawFrameVertices:    return "DrawIndexedPrimitive (frame vertices)";
    case OpPresent:              return "Present";
    case OpPassDraw:             return "Effect::Pass + DrawIndexedPrimitive";
    case OpCalls:                return "call group";
    case OpGuestCall:            return "guest call";
    case OpBufferData:           return "Buffer upload";
    case OpDrawPrimitive:        return "DrawPrimitive";
    default:                     return methodName(uint8_t(op));
    }
}

// What the thread that writes records knows: where they go and the state they leave. The main producer (Deferral)
// writes the ring; the side producer (HUD ahead, sideBegin) a linear buffer of its own whose records the main
// producer splices into the ring later (sideSplice).
struct Producer
{
    uint32_t* ring = nullptr;
    uint32_t head = 0;                  // words written
    uint32_t roomEnd = QueueWords;      // the head may advance to here without overwriting unrun records
    uint32_t unpublishedDraws = 0;
    uint32_t* last = nullptr;           // the payload, its words and the operation of the last record put
    uint32_t lastWords = 0;
    uint32_t lastOp = 0;
    bool inWindow = false;              // a deferral window is open (deferBegin; never on the side)
    // The device's frame, stream, indices and declaration as the queued calls leave them, for the results of draws.
    bool frameOpen = false;
    bool streamBound = false, indicesBound = false, declarationBound = false;
    UINT streamStride = 0;
    DWORD fvf = 0;
    // The parameter types of the last effect looked up (effect::paramTypes), valid while the object generation is
    // the same.
    reg32 typesEffect = 0;
    uint32_t typesGeneration = 0;
    const uint8_t* types = nullptr;
    uint32_t fpscr = 0;
    bool fpscrSent = false;
    uint32_t* records = nullptr;        // records per operation (the main producer's statistics; the side: scratch)
    bool* pending = nullptr;            // set by put (the main producer: g_deferPending; the side: scratch)
    bool side = false;
    uint8_t changed = 0;                // the side: bindings its calls changed (BindStream, BindIndices, BindDeclaration)
};

enum : uint8_t { BindStream = 1, BindIndices = 2, BindDeclaration = 4 };

struct Deferral : Producer
{
    DeferMode mode = DeferOff;
    int core = 1;
    int priority = pf::Thread::PriorityHigh + 6;

    // Callers holding the execution lock.
    WinApplication* app = nullptr;
    bool owned = false;                 // the calls of the guest thread with this fs base are queued
    reg32 ownerFs = 0;
    reg32 deviceGuest = 0;
    Device* device = nullptr;
    int ownerThread = 0;                // the owner's thread id (refreshBindings)
    // Drains that waited, by guest method address (0: native callers; the last slot: the others).
    struct Site { reg32 address; uint32_t count; uint32_t us; };
    Site sites[DeferSiteCount] = {};
    bool frameScope = true;             // calls stay queued between windows
    uint32_t statsHead = 0;             // head at the last statistics
    uint32_t drained = 0;               // head at the last completed drain
    uint32_t boundOnly = 0;             // objects only bindings hold (countBoundOnly)
    bool ignoreBoundOnly = false;       // setting defer_bound_only: binding calls queued regardless
    std::vector<Object*> deletes;       // filled by the queue run, emptied by drains

    // Shared with the queue thread.
    std::atomic<uint32_t> write{0};     // words published
    std::atomic<uint32_t> read{0};      // words run
    std::atomic<int> sleeping{0};       // the queue thread waits for wake
    std::atomic<int> waiting{0};        // a drain waits for done
    pf::Semaphore* wake = nullptr;
    pf::Semaphore* done = nullptr;
    pf::Thread* thread = nullptr;
    std::atomic<int> threadId{0};
    bool runningInline = false;
    x86::CPU runCpu;                    // passed to the queued methods, not read by them; guest calls' stack
    win32::MemMap* scratch = nullptr;   // guest stack of the queued guest calls (OpGuestCall)
    // A guest job runs on the queue thread (jobBegin..jobEnd): its Direct3D calls run at once, and a drain on the
    // queue thread's own stack (stackLo..+QueueStack) returns at once.
    std::atomic<bool> jobRunning{false};
    uintptr_t stackLo = 0;
    bool presentAtOnce = false;         // Present runs on the game thread (its hook does game work)

    // Statistics.
    DeferStats stats = {};
    std::atomic<uint32_t> runUs{0}, mismatches{0}, passes{0};
    std::atomic<uint32_t> errors[DeferOpCount] = {};
    std::atomic<HRESULT> errorCodes[DeferOpCount] = {};
    uint32_t logged = 0;
    uint32_t errorsLogged[DeferOpCount] = {};
};

Deferral s_defer;
uint32_t g_runningOp = 0;     // the record the queue thread runs (diagnostics)

// ---- Side producer (HUD ahead: display_thread.cpp) ----
//
// While the side window is open (s_sideOn), the queued calls of one host thread (s_sideThread) go to s_side, the
// others' to the ring as usual. A call the side cannot queue (any drain, a full side buffer, Present) stops it
// first: s_sideStop returns once the main producer's thread spliced the side's records, and the caller goes on as
// the main producer (the main producer's thread waits meanwhile).
const uint32_t SideWords = 1u << 16;            // 256 KiB (a race HUD: ~19k words, at most ~26k seen)
Producer s_side;
std::atomic<bool> s_sideOn{false};
uint32_t s_sideThread = 0;     // the side's thread: its thread pointer (TPIDRURO, one instruction to read)
void (*s_sideStop)() = nullptr;
uint32_t s_sideRecords[DeferOpCount];
bool s_sidePending = false;
uint32_t s_sideStops = 0, s_sideSplices = 0, s_sideWords = 0, s_sideBindingDiffers = 0, s_sideTechniqueDiffers = 0;
uint32_t s_lastTechniqueDiffers = 0;
// The side's records are never spliced (sideSink): it drops them when full, and its thread drains the ring as its
// producer (the main producer's thread is idle then).
bool s_sideSink = false;

inline uint32_t threadPointer()
{
    uint32_t v;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
    return v;
}

inline bool onSideThread()
{
    return __builtin_expect(s_sideOn.load(std::memory_order_relaxed), 0) && threadPointer() == s_sideThread;
}

// The producer of the calling thread.
inline Producer& prod()
{
    if (__builtin_expect(onSideThread(), 0))
        return s_side;
    return s_defer;
}

// A call the side producer cannot queue: on the side thread, it goes on as the main producer once the side records
// are spliced.
inline void sideStopHere()
{
    if (__builtin_expect(onSideThread(), 0) && !s_sideSink)
    {
        ++s_sideStops;
        s_sideStop();
    }
}

// fs is the owner's thread block, or the other one of its alias pair.
inline bool ownerBlock(reg32 fs)
{
    return s_defer.ownerFs == fs || (g_deferAliasFs[0] && s_defer.ownerFs == deferAliasOf(fs));
}

inline bool ownerHostThread(int thread)
{
    const int owner = s_defer.ownerThread;
    return thread == owner || (g_deferAliasFs[0] && ((thread == g_deferAliasThread[0] && owner == g_deferAliasThread[1])
                                                     || (thread == g_deferAliasThread[1] && owner == g_deferAliasThread[0])));
}

inline bool deferring(const x86::CPU& cpu)
{
    return s_defer.owned && ownerBlock(cpu.efs);
}

inline bool deferringDevice(const x86::CPU& cpu, reg32 guest)
{
    return deferring(cpu) && guest == s_defer.deviceGuest;
}

inline bool deferringDraw(const x86::CPU& cpu, reg32 guest)
{
    return deferringDevice(cpu, guest) && prod().frameOpen;
}

// Calls that change a binding: not deferred while an object is held only by bindings.
inline bool bindingsQueueable()
{
    return s_defer.boundOnly == 0 || s_defer.ignoreBoundOnly;
}

inline bool deferringBinding(const x86::CPU& cpu, reg32 guest)
{
    return deferringDevice(cpu, guest) && bindingsQueueable();
}

// Effect calls with a parameter handle: deferred for handles, not for names.
inline bool deferringEffect(const x86::CPU& cpu, reg32 handle)
{
    return deferring(cpu) && handle < 0x10000;
}

inline uint32_t clockUs()
{
    return sceKernelGetProcessTimeLow();
}

// The queue thread, at its waiting drain.
void notifyDrain()
{
    Deferral& d = s_defer;
    if (d.waiting.load(std::memory_order_seq_cst) == 1 && d.waiting.exchange(0) == 1)
        d.done->post();
}

inline bool isKind(const Object* object, Kind kind)
{
    return object && object->kind() == kind;
}

// The type of an effect parameter handle (effect::ParamNone: not one of the effect's); game thread.
uint8_t paramType(reg32 effect, reg32 handle, Producer& d)
{
    if (effect != d.typesEffect || d.typesGeneration != g_objectGeneration || !d.types)
    {
        d.types = effect::paramTypes(effect);
        d.typesEffect = effect;
        d.typesGeneration = g_objectGeneration;
    }
    const uint32_t i = handle - effect::ParamHandleBase;
    return d.types && i < effect::ParamHandleCount ? d.types[i] : uint8_t(effect::ParamNone);
}

// Device::draw's result for a primitive type with the geometry bound.
inline HRESULT typeResult(uint32_t type)
{
    return type >= 1 && type <= 6 ? D3D_OK : D3DERR_INVALIDCALL;
}

inline bool drawBindings(const Producer& d)
{
    return d.streamBound && d.indicesBound && (d.declarationBound || d.fvf) && d.streamStride;
}

// The bindings of the device after a call that ran at once; game thread, queue empty.
void refreshBindings()
{
    Deferral& d = s_defer;
    if (!d.device)
        return;
    // Another thread's direct call (a loader's, a loading screen's Present): the owner's queue may still hold a
    // Present, so the bindings stay as the owner left them and the frame is only ever marked closed from here.
    if (d.owned && d.ownerThread && !ownerHostThread(pf::Thread::currentId()))
    {
        if (d.device->stream() == nullptr)
            d.frameOpen = false;
        return;
    }
    d.device->bindings(d.streamBound, d.streamStride, d.indicesBound, d.declarationBound, d.fvf);
    d.frameOpen = d.device->stream() != nullptr;
}

// The result of a queued call for its payload w, as the method's checks of arguments, handles, object kinds and
// bindings give it; the bindings it changes are noted. Game thread, in queue order.
HRESULT expected(uint32_t op, const uint32_t* w, Producer& d)
{
    const HRESULT invalid = D3DERR_INVALIDCALL;
    switch (op)
    {
    case MethodSetTransform:        return w[2] ? D3D_OK : invalid;
    case MethodSetMaterial:         return w[1] ? D3D_OK : invalid;
    case MethodSetLight:            return w[2] && w[1] < 8 ? D3D_OK : invalid;
    case MethodLightEnable:         return w[1] < 8 ? D3D_OK : invalid;
    case MethodSetRenderState:      return w[1] < MaxRenderStates ? D3D_OK : invalid;
    case OpSetTextureStageState:    return w[1] < MaxStages && w[2] < D3DTSS_COUNT ? D3D_OK : invalid;
    case OpSetViewport:             return w[1] ? D3D_OK : invalid;
    case MethodSetTexture:
    {
        if (w[1] >= MaxSamplerStages)
            return D3D_OK;
        const Object* t = lookup(w[2]);
        return !t || isKind(t, KindTexture) || isKind(t, KindCubeTexture) || isKind(t, KindVolumeTexture)
            ? D3D_OK : invalid;
    }
    case MethodSetStreamSource:
    {
        if (w[1] != 0)
            return D3D_OK;
        const Object* b = lookup(w[2]);
        if (b && !isKind(b, KindVertexBuffer))
            return invalid;
        d.streamBound = b != nullptr;
        d.streamStride = w[4];
        d.changed |= BindStream;
        return D3D_OK;
    }
    case MethodSetIndices:
    {
        const Object* b = lookup(w[1]);
        if (b && !isKind(b, KindIndexBuffer))
            return invalid;
        d.indicesBound = b != nullptr;
        d.changed |= BindIndices;
        return D3D_OK;
    }
    case MethodSetVertexDeclaration:
        d.declarationBound = lookup(w[1]) != nullptr;
        d.fvf = 0;
        d.changed |= BindDeclaration;
        return D3D_OK;
    case OpSetFVF:
        d.declarationBound = false;
        d.fvf = w[1];
        d.changed |= BindDeclaration;
        return D3D_OK;
    case OpSetRenderTarget:
    {
        if (w[1] != 0)
            return w[1] < 4 && !w[2] ? D3D_OK : invalid;
        const Surface* s = static_cast<const Surface*>(lookup(w[2]));
        if (!s || s->role() == Surface::RoleDepth
            || (s->role() == Surface::RoleLevel && (!s->container() || !s->container()->desc().target)))
            return invalid;
        return D3D_OK;
    }
    case OpSetDepthStencilSurface:
    {
        const Surface* s = static_cast<const Surface*>(lookup(w[1]));
        return s && s->role() != Surface::RoleDepth ? invalid : D3D_OK;
    }
    case MethodDrawIndexedPrimitive:
    case OpDrawFrameVertices:       return drawBindings(d) ? typeResult(w[1]) : invalid;
    case OpDrawPrimitive:
        return d.streamBound && (d.declarationBound || d.fvf) && d.streamStride ? typeResult(w[1]) : invalid;
    case MethodDrawPrimitiveUP:
    {
        d.streamBound = false;
        d.streamStride = 0;
        d.changed |= BindStream;
        return (d.declarationBound || d.fvf) && w[4] && w[3] ? typeResult(w[1]) : invalid;
    }
    case MethodEffectSetInt:
    case MethodEffectSetFloat:
    {
        const uint8_t t = paramType(w[0], w[1], d);
        return t == effect::ParamInt || t == effect::ParamFloat ? D3D_OK : invalid;
    }
    case MethodEffectSetVector:
    case MethodEffectSetMatrix:
        return w[2] && paramType(w[0], w[1], d) == effect::ParamFloat ? D3D_OK : invalid;
    case MethodEffectSetVectorArray:
    case MethodEffectSetMatrixArray:
        return w[3] && paramType(w[0], w[1], d) == effect::ParamFloat ? D3D_OK : invalid;
    case OpSetMatrixProduct:
        return paramType(w[0], w[1], d) == effect::ParamFloat ? D3D_OK : invalid;
    case MethodEffectSetTexture:
    {
        if (paramType(w[0], w[1], d) != effect::ParamTexture)
            return invalid;
        const Object* t = lookup(w[2]);
        return !t || isKind(t, KindTexture) || isKind(t, KindCubeTexture) || isKind(t, KindVolumeTexture)
            ? D3D_OK : invalid;
    }
    case MethodEffectPass:          return effect::checkPass(w[0], w[1]);
    default:                        return D3D_OK;
    }
}

// A drain that waited us, at a guest method address.
void noteSite(reg32 site, uint32_t us)
{
    Deferral& d = s_defer;
    const uint32_t count = sizeof(d.sites) / sizeof(d.sites[0]);
    for (uint32_t i = 0; i < count; ++i)
    {
        Deferral::Site& s = d.sites[i];
        if (s.count == 0 || s.address == site || i == count - 1)
        {
            if (s.count == 0)
                s.address = i == count - 1 ? 0xffffffffu : site;
            ++s.count;
            s.us += us;
            return;
        }
    }
}

// The record's call ran with result h and returned expected to its caller; w: its payload of length words.
void noteResult(uint32_t op, const uint32_t* w, uint32_t length, HRESULT h, HRESULT expected)
{
    Deferral& d = s_defer;
    char words[LoggedWords * 11 + 1] = {};
    const auto text = [&]
    {
        int at = 0;
        for (uint32_t i = 0; i < length && i < LoggedWords; ++i)
            at += snprintf(words + at, sizeof(words) - at, " 0x%08x", unsigned(w[i]));
        return words;
    };
    if (h != expected && expected != NotReturned)
    {
        d.mismatches.fetch_add(1, std::memory_order_relaxed);
        if (d.logged < ResultLogLimit)
        {
            ++d.logged;
            pf::logInfo("flush_async: queued %s returned 0x%08x, its caller got 0x%08x; words%s", opName(op),
                        unsigned(h), unsigned(expected), text());
        }
    }
    if (h != D3D_OK)
    {
        d.errors[op].fetch_add(1, std::memory_order_relaxed);
        d.errorCodes[op].store(h, std::memory_order_relaxed);
        if (d.errorsLogged[op] < ErrorLogLimit)
        {
            ++d.errorsLogged[op];
            pf::logInfo("flush_async: %s returned 0x%08x (its caller got 0x%08x); words%s", opName(op), unsigned(h),
                        unsigned(expected), text());
        }
    }
}

// The result a queued call returns to its caller, that of the last record put; stored as its last word. Inside a
// flush: D3D_OK, stored as NotReturned, except for calls that change what draws need bound.
inline HRESULT queued()
{
    Producer& d = prod();
    const uint32_t op = d.lastOp;
    if (d.inWindow && op != MethodSetStreamSource && op != MethodSetIndices && op != MethodSetVertexDeclaration
        && op != OpSetFVF && op != MethodDrawPrimitiveUP)
    {
        d.last[d.lastWords] = NotReturned;
        return D3D_OK;
    }
    const HRESULT h = expected(op, d.last, d);
    d.last[d.lastWords] = h;
    return h;
}

// Runs the record at p; returns its length in words.
uint32_t runRecord(const uint32_t* p)
{
    Deferral& d = s_defer;
    WinApplication* app = d.app;
    x86::CPU& cpu = d.runCpu;
    const uint32_t op = p[0] & 0xff;
    const uint32_t length = p[0] >> 8;
    const uint32_t* w = p + 1;
    g_runningOp = op;
    const float* f = reinterpret_cast<const float*>(w);
    const auto dev2 = [&](reg32 guest) { return guest == d.deviceGuest ? d.device : device(guest); };
    const auto dev = [&] { return dev2(w[0]); };
    HRESULT h = D3D_OK;
    switch (op)
    {
    case MethodSetTransform:
        h = dev()->SetTransform(app, cpu, w[1], w[2] ? reinterpret_cast<const D3DMATRIX*>(w + 3) : nullptr);
        break;
    case MethodSetMaterial:
        h = dev()->SetMaterial(app, cpu, w[1] ? w + 2 : nullptr);
        break;
    case MethodSetLight:
        h = dev()->SetLight(app, cpu, w[1], w[2] ? w + 3 : nullptr);
        break;
    case MethodLightEnable:
        h = dev()->LightEnable(app, cpu, w[1], BOOL(w[2]));
        break;
    case MethodSetRenderState:
        h = dev()->SetRenderState(app, cpu, w[1], w[2]);
        break;
    case OpSetTextureStageState:
        h = dev()->SetTextureStageState(app, cpu, w[1], w[2], w[3]);
        break;
    case OpSetSamplerState:
        h = dev()->SetSamplerState(app, cpu, w[1], w[2], w[3]);
        break;
    case MethodSetTexture:
        h = dev()->SetTexture(app, cpu, w[1], lookup(w[2]));
        break;
    case MethodSetVertexDeclaration:
        h = dev()->SetVertexDeclaration(app, cpu, static_cast<VertexDeclaration*>(lookup(w[1])));
        break;
    case MethodSetStreamSource:
        h = dev()->SetStreamSource(app, cpu, w[1], static_cast<Buffer*>(lookup(w[2])), w[3], w[4]);
        break;
    case MethodSetIndices:
        h = dev()->SetIndices(app, cpu, static_cast<Buffer*>(lookup(w[1])));
        break;
    case MethodDrawIndexedPrimitive:
        h = dev()->DrawIndexedPrimitive(app, cpu, w[1], LONG(w[2]), w[3], w[4], w[5], w[6]);
        break;
    case MethodDrawPrimitiveUP:
        h = dev()->DrawPrimitiveUP(app, cpu, w[1], w[2], w[4] ? w + 5 : nullptr, w[3]);
        break;
    case OpDrawPrimitive:
        h = dev()->DrawPrimitive(app, cpu, w[1], w[2], w[3]);
        break;
    case MethodEffectSetInt:
        h = effect::setInt(app, cpu, w[0], w[1], x86::sreg32(w[2]));
        break;
    case MethodEffectSetFloat:
        h = effect::setFloat(app, cpu, w[0], w[1], asFloat(w[2]));
        break;
    case MethodEffectSetVector:
        h = effect::setVector(app, cpu, w[0], w[1], w[2] ? f + 3 : nullptr);
        break;
    case MethodEffectSetVectorArray:
        h = effect::setVectorArray(app, cpu, w[0], w[1], w[3] ? f + 4 : nullptr, w[2]);
        break;
    case MethodEffectSetMatrix:
        h = effect::setMatrix(app, cpu, w[0], w[1], w[2] ? f + 3 : nullptr);
        break;
    case MethodEffectSetMatrixArray:
        h = effect::setMatrixArray(app, cpu, w[0], w[1], w[3] ? f + 4 : nullptr, w[2]);
        break;
    case OpSetMatrixProduct:
    {
        const float* matrices[3] = { f + 4, f + 20, f + 36 };
        h = effect::setProduct(w[0], w[1], matrices, w[2], w[3]);
        break;
    }
    case MethodEffectSetTexture:
        h = effect::setTexture(app, cpu, w[0], w[1], w[2]);
        break;
    case MethodEffectBegin:
    {
        UINT passes = 0;
        h = effect::begin(app, cpu, w[0], w[1] ? &passes : nullptr, w[2]);
        if (w[1] && passes != w[3])
        {
            d.passes.fetch_add(1, std::memory_order_relaxed);
            if (d.logged < ResultLogLimit)
            {
                ++d.logged;
                pf::logInfo("flush_async: queued Effect::Begin stored %u passes, its caller got %u", unsigned(passes),
                            unsigned(w[3]));
            }
        }
        break;
    }
    case MethodEffectPass:
        h = effect::pass(app, cpu, w[0], w[1]);
        break;
    case MethodEffectEnd:
        h = effect::end(app, cpu, w[0]);
        break;
    case OpSetViewport:
        h = dev()->SetViewport(app, cpu, w[1] ? reinterpret_cast<const D3DVIEWPORT9*>(w + 2) : nullptr);
        break;
    case OpSetFVF:
        h = dev()->SetFVF(app, cpu, w[1]);
        break;
    case OpClear:
        h = dev()->Clear(app, cpu, w[1], w[6] ? reinterpret_cast<const D3DRECT*>(w + 7) : nullptr, w[2], w[3],
                         asFloat(w[4]), w[5]);
        break;
    case OpSetRenderTarget:
        h = dev()->SetRenderTarget(app, cpu, w[1], static_cast<Surface*>(lookup(w[2])));
        break;
    case OpSetDepthStencilSurface:
        h = dev()->SetDepthStencilSurface(app, cpu, static_cast<Surface*>(lookup(w[1])));
        break;
    case OpDrawFrameVertices:
    {
        Device* const target = dev();
        void* data = target->frameVertices(app, cpu, w[6]);
        if (data)
            memcpy(data, w + 7, w[6]);
        h = target->drawIndexedFrameVertices(app, cpu, w[1], w[2], w[3], w[4], w[5], data);
        break;
    }
    case OpPresent:
    {
        // No frame (another thread presented it meanwhile): nothing to show, and the queue thread never opens one.
        if (!dev()->stream())
        {
            static bool s_logged = false;
            if (!s_logged)
            {
                s_logged = true;
                pf::logInfo("flush_async: a queued Present found no frame (skipped)");
            }
            break;
        }
        // Present tests the rectangles for null only.
        const RECT rect = {};
        h = dev()->Present(app, cpu, w[1] ? &rect : nullptr, w[2] ? &rect : nullptr, w[3], w[4]);
        break;
    }
    case OpPassDraw:
    {
        const HRESULT passed = effect::pass(app, cpu, w[0], w[1]);
        if (__builtin_expect(passed != D3D_OK, 0))
            noteResult(MethodEffectPass, w, 2, passed, NotReturned);
        h = dev2(w[2])->DrawIndexedPrimitive(app, cpu, w[3], LONG(w[4]), w[5], w[6], w[7], w[8]);
        if (__builtin_expect(h != D3D_OK, 0))
            noteResult(MethodDrawIndexedPrimitive, w + 2, 7, h, NotReturned);
        h = D3D_OK;
        break;
    }
    case OpCalls:
    {
        const uint32_t* e = w;
        const uint32_t* end = w + length - 1;
        while (e < end)
        {
            const uint32_t kind = e[0] & 0xff, words = e[0] >> 8;
            const reg32 target = e[1], index = e[2];
            const uint32_t* data = e + 3;
            const float* floats = reinterpret_cast<const float*>(data);
            HRESULT r;
            uint32_t method;
            switch (kind)
            {
            case CallGroup::KindInt:
                r = effect::setInt(app, cpu, target, index, x86::sreg32(data[0]));
                method = MethodEffectSetInt;
                break;
            case CallGroup::KindFloat:
                r = effect::setFloat(app, cpu, target, index, floats[0]);
                method = MethodEffectSetFloat;
                break;
            case CallGroup::KindVector:
                r = effect::setVector(app, cpu, target, index, floats);
                method = MethodEffectSetVector;
                break;
            case CallGroup::KindVectorArray:
                r = effect::setVectorArray(app, cpu, target, index, floats, words / 4);
                method = MethodEffectSetVectorArray;
                break;
            case CallGroup::KindMatrix:
                r = effect::setMatrix(app, cpu, target, index, floats);
                method = MethodEffectSetMatrix;
                break;
            case CallGroup::KindProduct:
            {
                const float* matrices[3] = { floats + 1, floats + 17, floats + 33 };
                r = effect::setProduct(target, index, matrices, (words - 1) / 16, data[0]);
                method = OpSetMatrixProduct;
                break;
            }
            case CallGroup::KindEffectTexture:
                r = effect::setTexture(app, cpu, target, index, data[0]);
                method = MethodEffectSetTexture;
                break;
            case CallGroup::KindRenderState:
                r = dev2(target)->SetRenderState(app, cpu, index, data[0]);
                method = MethodSetRenderState;
                break;
            case CallGroup::KindDeviceTexture:
                r = dev2(target)->SetTexture(app, cpu, index, lookup(data[0]));
                method = MethodSetTexture;
                break;
            default:
                r = dev2(target)->SetTransform(app, cpu, index, reinterpret_cast<const D3DMATRIX*>(data));
                method = MethodSetTransform;
                break;
            }
            if (__builtin_expect(r != D3D_OK, 0))
                noteResult(method, e + 1, 2 + words, r, NotReturned);
            e += 3 + words;
        }
        break;
    }
    case OpFpscr:
        if (readFpscr() != w[0])
            writeFpscr(w[0]);
        break;
    case OpGuestCall:
    {
        // The arguments and the blob on the scratch stack, as the guest pushed them: return address, self, args.
        const uint32_t n = w[2] & 0xff, blobArg = (w[2] >> 8) & 0xff, blobWords = w[2] >> 16;
        const reg32 top = d.scratch->getBlockStart() + d.scratch->getBlockSize();
        const reg32 sp = (top - 4 * (2 + n + blobWords)) & ~15u;
        reg32* stack = &app->getMemory<reg32>(sp);
        stack[0] = 0;
        stack[1] = w[1];
        memcpy(stack + 2, w + 3, size_t(n) * 4);
        if (blobArg < n)
        {
            memcpy(stack + 2 + n, w + 3 + n, size_t(blobWords) * 4);
            if (stack[2 + blobArg])
                stack[2 + blobArg] = sp + 4 * (2 + n);
        }
        cpu.esp = sp;
        reinterpret_cast<MethodPtr>(uintptr_t(w[0]))(app, cpu);
        h = HRESULT(cpu.eax);
        break;
    }
    case OpBufferData:
    {
        Object* const object = lookup(w[0]);
        if (isKind(object, KindVertexBuffer) || isKind(object, KindIndexBuffer))
            static_cast<Buffer*>(object)->upload(w[1], w[2], w[3], w + 4);
        else
            h = D3DERR_INVALIDCALL;
        break;
    }
    default:
        pf::fatal("flush_async: queue record 0x%08x", unsigned(p[0]));
    }
    if (op != OpFpscr)
    {
        const HRESULT returned = HRESULT(w[length - 1]);
        if (__builtin_expect(h != D3D_OK || h != returned, 0))
            noteResult(op, w, length - 1, h, returned);
    }
    return 1 + length;
}

// Runs the records [from, to); returns to.
uint32_t runRecords(uint32_t from, uint32_t to, bool publish)
{
    Deferral& d = s_defer;
    uint32_t r = from, n = 0;
    while (r != to)
    {
        const uint32_t* p = d.ring + (r & QueueMask);
        if ((p[0] & 0xff) == OpWrap)
        {
            r += QueueWords - (r & QueueMask);
            continue;
        }
        // Setting debug_queue_watch=<guest address> (hex, default off): logs the queued records that change that word.
        static const reg32 s_watch = reg32(strtoul(pf::Config::getString("debug_queue_watch", "0"), nullptr, 16));
        const reg32 before = s_watch ? reg32(d.app->getMemory<reg32>(s_watch)) : 0u;
        r += runRecord(p);
        if (__builtin_expect(s_watch != 0, 0) && reg32(d.app->getMemory<reg32>(s_watch)) != before)
        {
            static int s_logged = 0;
            if (s_logged++ < 20)
                pf::logError("debug_queue_watch: [0x%08x] 0x%08x -> 0x%08x by queued %s, words %08x %08x %08x %08x %08x %08x",
                             unsigned(s_watch), unsigned(before), unsigned(reg32(d.app->getMemory<reg32>(s_watch))),
                             opName(p[0] & 0xff), p[1], p[2], p[3], p[4], p[5], p[6]);
        }
        if (publish && (++n & ReadPublishMask) == 0)
        {
            d.read.store(r, std::memory_order_seq_cst);
            notifyDrain();
        }
    }
    return r;
}

// DeferInline: the draining thread runs everything queued.
void runInline()
{
    Deferral& d = s_defer;
    const uint32_t start = clockUs();
    const uint32_t fpscr = readFpscr();
    d.runningInline = true;
    const uint32_t r = runRecords(d.read.load(std::memory_order_relaxed), d.head, false);
    d.runningInline = false;
    if (readFpscr() != fpscr)
        writeFpscr(fpscr);
    d.read.store(r, std::memory_order_relaxed);
    const uint32_t us = clockUs() - start;
    d.runUs.fetch_add(us, std::memory_order_relaxed);
    pf::perf::event(pf::perf::EventQueueRunUs, us);
}

int queueEntry(void*)
{
    Deferral& d = s_defer;
    d.threadId.store(pf::Thread::currentId(), std::memory_order_seq_cst);
    {
        char here;
        d.stackLo = reinterpret_cast<uintptr_t>(&here) + 4096 - QueueStack;
    }
    if (pf::perf::enabled())
        pf::perf::trackThread("d3d9_queue");
    uint32_t r = d.read.load(std::memory_order_relaxed);
    for (;;)
    {
        uint32_t w = d.write.load(std::memory_order_acquire);
        if (w == r)
        {
            const uint32_t start = clockUs();
            for (uint32_t spin = 1; w == r; ++spin)
            {
                if ((spin & SpinClockMask) == 0 && clockUs() - start >= IdleSpinUs)
                    break;
                w = d.write.load(std::memory_order_acquire);
            }
            if (w == r)
            {
                d.sleeping.store(1, std::memory_order_seq_cst);
                if (d.write.load(std::memory_order_seq_cst) == r || d.sleeping.exchange(0) == 0)
                    d.wake->wait();
                continue;
            }
        }
        const uint32_t start = clockUs();
        const uint32_t from = r;
        r = runRecords(r, w, true);
        const uint32_t us = clockUs() - start;
        if (__builtin_expect(pf::timeline::recording(), 0))
            pf::timeline::span(pf::timeline::KindQueueRun, start, start + us, r - from);
        d.runUs.fetch_add(us, std::memory_order_relaxed);
        pf::perf::event(pf::perf::EventQueueRunUs, us);
        d.read.store(r, std::memory_order_seq_cst);
        notifyDrain();
    }
    return 0;
}

// Makes the written records visible to the queue thread and wakes it.
void publish()
{
    Deferral& d = s_defer;
    if (__builtin_expect(onSideThread(), 0) && !s_sideSink)
        return;
    d.unpublishedDraws = 0;
    if (d.mode != DeferThread)
        return;
    d.write.store(d.head, std::memory_order_seq_cst);
    if (d.sleeping.load(std::memory_order_seq_cst) == 1 && d.sleeping.exchange(0) == 1)
        d.wake->post();
}

// Until the queue has run up to target.
void waitRead(uint32_t target)
{
    Deferral& d = s_defer;
    const auto reached = [&] { return int32_t(d.read.load(std::memory_order_acquire) - target) >= 0; };
    if (reached())
        return;
    const uint32_t start = clockUs();
    for (uint32_t spin = 1; !reached(); ++spin)
    {
        if ((spin & SpinClockMask) != 0 || clockUs() - start < WaitSpinUs)
            continue;
        d.waiting.store(1, std::memory_order_seq_cst);
        if (reached())
        {
            // The queue thread took the flag: its post is consumed.
            if (d.waiting.exchange(0) == 0)
                d.done->wait();
            break;
        }
        d.done->wait();
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint32_t us = clockUs() - start;
    if (__builtin_expect(pf::timeline::recording(), 0))
        pf::timeline::span(pf::timeline::KindDrain, start, start + us);
    d.stats.waitUs += us;
    pf::perf::event(pf::perf::EventDrainWaits, 1);
    pf::perf::event(pf::perf::EventDrainWaitUs, us);
}

// Room for words more words at the head.
void makeRoom(uint32_t words)
{
    Deferral& d = s_defer;
    if (int32_t(d.head + words - d.roomEnd) <= 0)
        return;
    d.roomEnd = d.read.load(std::memory_order_acquire) + QueueWords;
    if (int32_t(d.head + words - d.roomEnd) <= 0)
        return;
    if (d.mode == DeferInline)
    {
        runInline();
    }
    else
    {
        publish();
        waitRead(d.head + words - QueueWords);
    }
    d.roomEnd = d.read.load(std::memory_order_acquire) + QueueWords;
}

// put when the record does not fit before the ring's end or before the unrun records.
uint32_t* put(uint32_t op, uint32_t words);

__attribute__((noinline)) uint32_t* putSlow(uint32_t op, uint32_t words)
{
    if (__builtin_expect(onSideThread(), 0))
    {
        if (s_sideSink)
        {
            s_side.head = 0;    // dropped
            s_side.last = nullptr;
            s_side.lastWords = 0;
            s_side.lastOp = 0;
            return put(op, words);
        }
        // The side buffer is full: the records so far are spliced, this one goes to the ring.
        sideStopHere();
        return put(op, words);
    }
    Deferral& d = s_defer;
    const uint32_t need = words + 2;
    uint32_t at = d.head & QueueMask;
    if (at + need > QueueWords)
    {
        const uint32_t skip = QueueWords - at;
        makeRoom(skip + need);
        d.ring[at] = OpWrap;
        d.head += skip;
        at = 0;
    }
    else
    {
        makeRoom(need);
    }
    uint32_t* p = d.ring + at;
    p[0] = op | (words + 1) << 8;
    d.head += need;
    ++d.stats.records[op];
    g_deferPending = true;
    d.last = p + 1;
    d.lastWords = words;
    d.lastOp = op;
    return p + 1;
}

// Appends a record of words payload words and the result word, and returns its payload.
inline uint32_t* put(uint32_t op, uint32_t words)
{
    Producer& d = prod();
    const uint32_t need = words + 2;
    const uint32_t at = d.head & QueueMask;
    if (__builtin_expect(at + need > QueueWords || int32_t(d.head + need - d.roomEnd) > 0, 0))
        return putSlow(op, words);
    uint32_t* p = d.ring + at;
    p[0] = op | (words + 1) << 8;
    d.head += need;
    ++d.records[op];
    *d.pending = true;
    d.last = p + 1;
    d.lastWords = words;
    d.lastOp = op;
    return p + 1;
}

// A draw was queued: the records are published every PublishDraws draws.
inline void publishDraw()
{
    Producer& d = prod();
    if (++d.unpublishedDraws >= PublishDraws && !d.side)
        publish();
}

inline void copyWords(uint32_t* to, const void* from, uint32_t words)
{
    memcpy(to, from, size_t(words) * 4);
}

// A call of an open window that runs at once.
inline void fallback()
{
    ++s_defer.stats.fallbacks;
    drain();
}

void startThread()
{
    Deferral& d = s_defer;
    d.wake = new pf::Semaphore("d3d9_queue_wake", 0);
    d.done = new pf::Semaphore("d3d9_queue_done", 0);
    d.thread = new pf::Thread("d3d9_queue", &queueEntry, nullptr, d.priority, QueueStack,
                              pf::Thread::Cpu0 << d.core);
    d.thread->start();
    pf::logInfo("flush_async: queue thread on core %d, priority %d", d.core, d.priority);
}

}

void Capture::clear()
{
    mode = Record;
    words.clear();
    calls.clear();
    cpus.clear();
    next = 0;
    replayed = 0;
    differs = false;
    differingCall = 0;
    expected = got = MethodCount;
    differingWord = expectedWord = gotWord = 0;
}

const char* methodName(uint8_t method)
{
    return method < MethodCount ? s_methodNames[method] : "none";
}

void begin(Capture& capture, Capture::Mode mode)
{
    drain();
    capture.mode = mode;
    capture.next = 0;
    capture.replayed = 0;
    s_anyCapture = true;
    s_captureThreads.get().capture = &capture;
    s_captureThreads.get().paused = 0;
}

void end()
{
    s_captureThreads.get().capture = nullptr;
}

bool capturing()
{
    return s_anyCapture && s_captureThreads.get().capture != nullptr;
}

reg32 calloutAddress(uint32_t index)
{
    return s_calloutMemory->getBlockStart() + 4 * index;
}

void setCalloutTarget(uint32_t index, reg32 target)
{
    s_calloutTargets[index] = target;
}

void init(WinApplication* app)
{
    s_app = app;
    s_calloutMemory = new MemMap(4096);
    for (uint32_t i = 0; i < CalloutCount; ++i)
    {
        app->getMemory<x86::reg32>(calloutAddress(i)) = calloutAddress(i);
        char name[32];
        snprintf(name, sizeof(name), "d3d9 callout %u", unsigned(i));
        app->registerMethod(calloutAddress(i), { name, s_calloutMethods[i] });
    }
}

void callGuest(WinApplication* app, x86::CPU& cpu, reg32 address)
{
    if (active())
        runGuest(app, cpu, address);
    else
        app->dynamic_call(address, cpu);
}

// ---- Deferral ----

void configureDeferral(DeferMode mode, bool frame, int core, int priority)
{
    Deferral& d = s_defer;
    if (d.ring)
        return;
    d.mode = mode;
    d.frameScope = frame;
    d.ignoreBoundOnly = pf::Config::getBool("defer_bound_only", true);
    d.core = core;
    d.priority = priority;
    d.records = d.stats.records;
    d.pending = &g_deferPending;
    if (mode != DeferOff)
        d.ring = new uint32_t[QueueWords];
}

bool deferBegin(WinApplication* app, x86::CPU& cpu, reg32 guest)
{
    Deferral& d = s_defer;
    if (d.mode == DeferOff || d.inWindow || onSideThread() || (s_anyCapture && s_captureThreads.get().capture)
        || (d.owned && !ownerBlock(cpu.efs)))
        return false;
    if (!d.device)
    {
        Object* object = lookup(guest);
        if (!object || object->kind() != KindDevice)
            return false;
        if (!d.app)
        {
            d.app = app;
            d.runCpu = cpu;
            if (d.mode == DeferThread)
                startThread();
        }
        d.deviceGuest = guest;
        d.device = static_cast<Device*>(object);
        refreshBindings();
    }
    else if (guest != d.deviceGuest)
    {
        return false;
    }
    const uint32_t fpscr = readFpscr();
    if (!d.fpscrSent || fpscr != d.fpscr)
    {
        put(OpFpscr, 1)[0] = fpscr;
        d.fpscr = fpscr;
        d.fpscrSent = true;
    }
    d.owned = true;
    d.ownerFs = cpu.efs;
    d.ownerThread = pf::Thread::currentId();
    g_deferOwnerFs = cpu.efs;
    d.inWindow = true;
    ++d.stats.windows;
    return true;
}

void setDeferAlias(reg32 fsA, int threadA, reg32 fsB, int threadB)
{
    g_deferAliasThread[0] = threadA;
    g_deferAliasThread[1] = threadB;
    g_deferAliasFs[1] = fsB;
    g_deferAliasFs[0] = fsA;
}

void deferEnd()
{
    Deferral& d = s_defer;
    publish();
    d.inWindow = false;
    if (!d.frameScope)
    {
        d.owned = false;
        g_deferOwnerFs = 0;
    }
}

void afterDirect()
{
    refreshBindings();
}

void deviceGone(const Device* device)
{
    Deferral& d = s_defer;
    if (device != d.device)
        return;
    d.owned = false;
    g_deferOwnerFs = 0;
    d.inWindow = false;
    d.device = nullptr;
    d.deviceGuest = 0;
}

// Drains by caller, for logNativeDrains: native callers (site 0) by host return address, guest methods by their slot
// and the guest return address (g_methodCaller).
struct NativeDrain { uintptr_t at; reg32 site; uint32_t count, us; };
NativeDrain s_nativeDrains[12];

void noteNativeDrain(uintptr_t at, reg32 site, uint32_t us)
{
    const uint32_t count = sizeof(s_nativeDrains) / sizeof(s_nativeDrains[0]);
    for (uint32_t i = 0; i < count; ++i)
    {
        NativeDrain& e = s_nativeDrains[i];
        if (e.count == 0 || (e.at == at && e.site == site) || i == count - 1)
        {
            if (e.count == 0)
            {
                e.at = i == count - 1 ? 0 : at;
                e.site = i == count - 1 ? 0 : site;
            }
            ++e.count;
            e.us += us;
            return;
        }
    }
}

uint32_t s_drainCalls = 0;

uint32_t deferHead()
{
    return s_defer.head;
}

uint32_t drainCalls()
{
    return s_drainCalls;
}

void drainSlow(reg32 site)
{
    Deferral& d = s_defer;
    if (d.jobRunning.load(std::memory_order_relaxed)
        && reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - d.stackLo < QueueStack)
        return;
    sideStopHere();
    ++s_drainCalls;
    if (d.head != d.drained)
    {
        if (d.mode == DeferInline)
        {
            runInline();
        }
        else if (int32_t(d.read.load(std::memory_order_acquire) - d.head) < 0)
        {
            publish();
            ++d.stats.drains;
            if (d.inWindow)
                ++d.stats.windowDrains;
            const uint32_t start = clockUs();
            waitRead(d.head);
            const uint32_t waited = clockUs() - start;
            noteSite(site, waited);
            if (site == 0)
                noteNativeDrain(reinterpret_cast<uintptr_t>(__builtin_return_address(0)), 0, waited);
            else
                noteNativeDrain(g_methodCaller, site, waited);
            // Native callers that waited over 1 ms: their host return addresses (offsets from drainSlow), once each.
            if (site == 0 && waited > 1000)
            {
                static uintptr_t s_seen[24] = {};
                const uintptr_t at = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
                for (uintptr_t& slot : s_seen)
                {
                    if (slot == at)
                        break;
                    if (!slot)
                    {
                        slot = at;
                        pf::logInfo("d3d_defer: native drain from %p (drainSlow %p) waited %u us", reinterpret_cast<void*>(at),
                                    reinterpret_cast<void*>(&drainSlow), unsigned(waited));
                        break;
                    }
                }
            }
        }
        else
        {
            std::atomic_thread_fence(std::memory_order_acquire);
        }
        d.drained = d.head;
    }
    // While a side producer's records wait for their splice, objects they use stay (the next drain deletes them).
    if (!__atomic_load_n(&g_sideWindow, __ATOMIC_ACQUIRE) || onSideThread())
    {
        for (Object* object : d.deletes)
            delete object;
        d.stats.deletes += uint32_t(d.deletes.size());
        d.deletes.clear();
    }
    g_deferPending = false;
}

DeferStats takeDeferStats()
{
    Deferral& d = s_defer;
    DeferStats s = d.stats;
    s.words = d.head - d.statsHead;
    d.statsHead = d.head;
    s.calls = 0;
    for (uint32_t i = 0; i < DeferOpCount; ++i)
        s.calls += s.records[i];
    s.runUs = d.runUs.exchange(0, std::memory_order_relaxed);
    s.mismatches = d.mismatches.exchange(0, std::memory_order_relaxed);
    s.passes = d.passes.exchange(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < DeferOpCount; ++i)
    {
        s.errors[i] = d.errors[i].exchange(0, std::memory_order_relaxed);
        s.errorCodes[i] = d.errorCodes[i].load(std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < DeferSiteCount; ++i)
    {
        s.sites[i] = DeferStats::Site{ d.sites[i].address, d.sites[i].count, d.sites[i].us };
        d.sites[i] = Deferral::Site{};
    }
    d.stats = DeferStats{};
    return s;
}

const char* deferOpName(uint32_t op)
{
    return opName(op);
}

void logNativeDrains()
{
    char line[600];
    size_t at = 0;
    line[0] = 0;
    for (NativeDrain& e : s_nativeDrains)
    {
        if (e.count && e.site && at < sizeof(line) - 96)
            at += size_t(snprintf(line + at, sizeof(line) - at, " %s(0x%08x) from 0x%08x %u/%.1fms",
                                  drainSiteName(e.site), unsigned(e.site), unsigned(e.at), unsigned(e.count),
                                  double(e.us) / 1000.0));
        else if (e.count && at < sizeof(line) - 48)
            at += size_t(snprintf(line + at, sizeof(line) - at, " %p %u/%.1fms", reinterpret_cast<void*>(e.at),
                                  unsigned(e.count), double(e.us) / 1000.0));
        e = NativeDrain{};
    }
    if (line[0])
        pf::logInfo("d3d_defer: drains by caller (native: return address, drainSlow %p):%s",
                    reinterpret_cast<void*>(&drainSlow), line);
}

const char* drainSiteName(reg32 address)
{
    if (address == 0)
        return "native callers";
    if (address == 0xffffffffu)
        return "others";
    const char* name = s_app ? s_app->getMethodName(address) : nullptr;
    return name ? name : "?";
}

void queueGuestCall(void (*method)(WinApplication*, x86::CPU&), reg32 self, const reg32* args, uint32_t count, uint32_t blobArg,
                    const void* blob, uint32_t blobBytes)
{
    Deferral& d = s_defer;
    if (!d.scratch)
    {
        d.scratch = new win32::MemMap(64 * 1024, win32::MemMap::Low);
        pf::logInfo("d3d_defer: guest-call stack 0x%08x..0x%08x", unsigned(d.scratch->getBlockStart()),
                    unsigned(d.scratch->getBlockStart() + d.scratch->getBlockSize()));
    }
    const uint32_t blobWords = blobArg < count ? (blobBytes + 3) / 4 : 0;
    uint32_t* w = put(OpGuestCall, 3 + count + blobWords);
    w[0] = uint32_t(reinterpret_cast<uintptr_t>(method));
    w[1] = self;
    w[2] = count | (blobArg & 0xff) << 8 | blobWords << 16;
    copyWords(w + 3, args, count);
    if (blobWords)
    {
        w[3 + count + blobWords - 1] = 0;
        memcpy(w + 3 + count, blob, blobBytes);
    }
    w[3 + count + blobWords] = D3D_OK;
}

void publishQueue()
{
    publish();
}

void jobBegin()
{
    s_defer.jobRunning.store(true, std::memory_order_relaxed);
}

void jobEnd()
{
    s_defer.jobRunning.store(false, std::memory_order_relaxed);
}

// ---- Side producer ----

namespace
{
// The bindings the side assumed at its start (checked against the main producer's at the splice).
struct SideStart { bool streamBound, indicesBound, declarationBound, frameOpen; UINT streamStride; DWORD fvf; };
SideStart s_sideStart = {};
uint32_t s_sideLogged = 0;
}

bool sideBegin(void (*stop)(), bool copyBindings)
{
    Deferral& m = s_defer;
    if (m.mode != DeferThread || !m.device || !m.ring || !m.owned || s_sideOn.load(std::memory_order_relaxed))
        return false;
    if (!m.scratch)
        return false;   // effect calls need it (queueGuestCall): made by the main producer's first one
    Producer& s = s_side;
    if (!s.ring)
        s.ring = new uint32_t[SideWords];
    s.head = 0;
    // debug_side_words=N (test): a smaller side buffer, so a HUD stops part-way and is handed off (the fallback path
    // a race HUD of ~19k words never takes).
    static const uint32_t s_sideRoom = std::min<uint32_t>(SideWords,
        std::max(1024, pf::Config::getInt("debug_side_words", int(SideWords))));
    s.roomEnd = s_sideRoom;
    s.unpublishedDraws = 0;
    s.last = nullptr;
    s.lastWords = 0;
    s.lastOp = 0;
    s.inWindow = false;
    if (copyBindings)
    {
        s.frameOpen = m.frameOpen;
        s.streamBound = m.streamBound;
        s.indicesBound = m.indicesBound;
        s.declarationBound = m.declarationBound;
        s.streamStride = m.streamStride;
        s.fvf = m.fvf;
    }
    else
    {
        // As the HUD's prelude in 0x730cb0 leaves them: in a frame, the wrapper's declaration set.
        s.frameOpen = true;
        s.streamBound = false;
        s.indicesBound = false;
        s.declarationBound = true;
        s.streamStride = 0;
        s.fvf = 0;
    }
    s_sideStart = SideStart{ s.streamBound, s.indicesBound, s.declarationBound, s.frameOpen, s.streamStride, s.fvf };
    s.typesEffect = 0;
    s.typesGeneration = 0;
    s.types = nullptr;
    s.fpscr = m.fpscr;
    s.fpscrSent = true;
    s.records = s_sideRecords;
    s.pending = &s_sidePending;
    s.side = true;
    s.changed = 0;
    sideTechniquesReset();
    s_sideStop = stop;
    s_sideThread = threadPointer();
    __atomic_store_n(&g_sideWindow, true, __ATOMIC_SEQ_CST);
    s_sideOn.store(true, std::memory_order_seq_cst);
    return true;
}

void sideEnd()
{
    if (s_sideThread == threadPointer())
        s_sideOn.store(false, std::memory_order_seq_cst);
}

uint32_t sideSplice()
{
    Deferral& m = s_defer;
    Producer& s = s_side;
    s_sideOn.store(false, std::memory_order_seq_cst);
    __atomic_store_n(&g_sideWindow, false, __ATOMIC_SEQ_CST);
    std::atomic_thread_fence(std::memory_order_acquire);
    s_lastTechniqueDiffers = sideTechniquesSplice();
    s_sideTechniqueDiffers += s_lastTechniqueDiffers;
    const SideStart& a = s_sideStart;
    if (a.frameOpen != m.frameOpen || ((a.streamBound != m.streamBound || a.streamStride != m.streamStride)
                                       && (s.changed & BindStream) == 0)
        || (a.indicesBound != m.indicesBound && (s.changed & BindIndices) == 0)
        || ((a.declarationBound != m.declarationBound || a.fvf != m.fvf) && (s.changed & BindDeclaration) == 0))
    {
        ++s_sideBindingDiffers;
        if (s_sideLogged < 8)
        {
            ++s_sideLogged;
            pf::logInfo("d3d_defer: side producer assumed frame %d stream %d/%u indices %d declaration %d fvf 0x%x, "
                        "the ring had %d %d/%u %d %d 0x%x (changed by the side: 0x%x)", a.frameOpen, a.streamBound,
                        unsigned(a.streamStride), a.indicesBound, a.declarationBound, unsigned(a.fvf), m.frameOpen,
                        m.streamBound, unsigned(m.streamStride), m.indicesBound, m.declarationBound, unsigned(m.fvf),
                        unsigned(s.changed));
        }
    }
    const uint32_t words = s.head;
    for (uint32_t at = 0; at < words;)
    {
        const uint32_t header = s.ring[at];
        const uint32_t op = header & 0xff, length = header >> 8;     // payload words with the result word
        uint32_t* w = put(op, length - 1);
        memcpy(w, s.ring + at + 1, size_t(length) * 4);
        at += 1 + length;
    }
    if (s.changed & BindStream)
    {
        m.streamBound = s.streamBound;
        m.streamStride = s.streamStride;
    }
    if (s.changed & BindIndices)
        m.indicesBound = s.indicesBound;
    if (s.changed & BindDeclaration)
    {
        m.declarationBound = s.declarationBound;
        m.fvf = s.fvf;
    }
    s.head = 0;
    s.changed = 0;
    if (words)
        publish();
    ++s_sideSplices;
    s_sideWords += words;
    return words;
}

void sideSink()
{
    if (onSideThread())
        s_sideSink = true;
}

void sideDiscard()
{
    s_sideSink = false;
    s_sideOn.store(false, std::memory_order_seq_cst);
    __atomic_store_n(&g_sideWindow, false, __ATOMIC_SEQ_CST);
    s_side.head = 0;
    s_side.changed = 0;
    sideTechniquesReset();
}

bool onSideProducer()
{
    return onSideThread();
}

uint32_t sideLastTechniqueDiffers()
{
    return s_lastTechniqueDiffers;
}

void sideStats(uint32_t& splices, uint32_t& stops, uint32_t& words, uint32_t& bindingDiffers)
{
    splices = s_sideSplices;
    stops = s_sideStops;
    words = s_sideWords;
    bindingDiffers = s_sideBindingDiffers + s_sideTechniqueDiffers;
    s_sideSplices = s_sideStops = s_sideWords = s_sideBindingDiffers = s_sideTechniqueDiffers = 0;
}

const char* runningOpName()
{
    return opName(g_runningOp);
}

bool deferringLock(const x86::CPU& cpu)
{
    return deferring(cpu);
}

bool drainWouldWait(const x86::CPU& cpu)
{
    const Deferral& d = s_defer;
    return d.mode == DeferThread && deferring(cpu) && !__atomic_load_n(&g_sideWindow, __ATOMIC_ACQUIRE)
        && !onQueueThread() && int32_t(d.read.load(std::memory_order_acquire) - d.head) < 0;
}

bool deferringFrame(const x86::CPU& cpu)
{
    return deferring(cpu) && prod().frameOpen;
}

bool queueUpload(const x86::CPU& cpu, reg32 buffer, uint32_t offset, uint32_t size, uint32_t flags, const void* bytes)
{
    const uint32_t words = (size + 3) / 4;
    if (!deferring(cpu) || 5 + words > MaxRecordWords)
        return false;
    uint32_t* w = put(OpBufferData, 4 + words);
    w[0] = buffer;
    w[1] = offset;
    w[2] = size;
    w[3] = flags;
    if (words)
    {
        w[4 + words - 1] = 0;
        memcpy(w + 4, bytes, size);
    }
    w[4 + words] = D3D_OK;
    return true;
}

void setPresentAtOnce(bool atOnce)
{
    s_defer.presentAtOnce = atOnce;
}

bool onQueueThread()
{
    const Deferral& d = s_defer;
    if (d.runningInline)
        return true;
    const int id = d.threadId.load(std::memory_order_relaxed);
    return id != 0 && pf::Thread::currentId() == id;
}

void deleteLater(Object* object)
{
    s_defer.deletes.push_back(object);
}

void countBoundOnly(int delta)
{
    s_defer.boundOnly += uint32_t(delta);
}

// ---- Device ----

// The calls that are not queued, of the methods called most.
#define NFSU_DIRECT static __attribute__((noinline)) HRESULT
NFSU_DIRECT setRenderStateDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD state, DWORD value);
NFSU_DIRECT setTextureDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD stage, reg32 texture);
NFSU_DIRECT drawIndexedPrimitiveDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, LONG baseVertex,
                                       UINT minIndex, UINT vertices, UINT startIndex, UINT count);
NFSU_DIRECT effectSetIntDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, x86::sreg32 value);
NFSU_DIRECT effectSetFloatDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, float value);
NFSU_DIRECT effectSetVectorDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* vector);
NFSU_DIRECT effectSetVectorArrayDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle,
                                       const float* vectors, UINT count);
NFSU_DIRECT effectSetMatrixDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* matrix);
NFSU_DIRECT effectSetMatrixProductDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle,
                                         const float* a, const float* b, const float* c);
NFSU_DIRECT effectSetTextureDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, reg32 texture);
NFSU_DIRECT effectPassDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, UINT pass);
#undef NFSU_DIRECT

HRESULT setTransform(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD state, const float* matrix)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(MethodSetTransform, matrix ? 19 : 3);
        w[0] = guest;
        w[1] = state;
        w[2] = matrix ? 1 : 0;
        if (matrix)
            copyWords(w + 3, matrix, 16);
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodSetTransform);
        r.word(guest);
        r.word(state);
        r.floats(matrix, 16);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetTransform(app, cpu, state, reinterpret_cast<const D3DMATRIX*>(matrix));
        r.done(h);
        return h;
    }
    return device(guest)->SetTransform(app, cpu, state, reinterpret_cast<const D3DMATRIX*>(matrix));
}

HRESULT setMaterial(WinApplication* app, x86::CPU& cpu, reg32 guest, const DWORD* material)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(MethodSetMaterial, material ? 19 : 2);
        w[0] = guest;
        w[1] = material ? 1 : 0;
        if (material)
            copyWords(w + 2, material, 17);
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodSetMaterial);
        r.word(guest);
        r.dwords(material, 17);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetMaterial(app, cpu, material);
        r.done(h);
        return h;
    }
    return device(guest)->SetMaterial(app, cpu, material);
}

HRESULT setLight(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD index, const DWORD* light)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(MethodSetLight, light ? 29 : 3);
        w[0] = guest;
        w[1] = index;
        w[2] = light ? 1 : 0;
        if (light)
            copyWords(w + 3, light, 26);
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodSetLight);
        r.word(guest);
        r.word(index);
        r.dwords(light, 26);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetLight(app, cpu, index, light);
        r.done(h);
        return h;
    }
    return device(guest)->SetLight(app, cpu, index, light);
}

HRESULT lightEnable(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD index, BOOL enable)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(MethodLightEnable, 3);
        w[0] = guest;
        w[1] = index;
        w[2] = reg32(enable);
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodLightEnable);
        r.word(guest);
        r.word(index);
        r.word(enable);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->LightEnable(app, cpu, index, enable);
        r.done(h);
        return h;
    }
    return device(guest)->LightEnable(app, cpu, index, enable);
}

HRESULT setRenderState(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD state, DWORD value)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(MethodSetRenderState, 3);
        w[0] = guest;
        w[1] = state;
        w[2] = value;
        return queued();
    }
    return setRenderStateDirect(app, cpu, guest, state, value);
}

HRESULT setRenderStateDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD state, DWORD value)
{
    drain();
    if (active())
    {
        Record r(MethodSetRenderState);
        r.word(guest);
        r.word(state);
        r.word(value);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetRenderState(app, cpu, state, value);
        r.done(h);
        return h;
    }
    return device(guest)->SetRenderState(app, cpu, state, value);
}

HRESULT setTextureStageState(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD stage, DWORD type, DWORD value)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(OpSetTextureStageState, 4);
        w[0] = guest;
        w[1] = stage;
        w[2] = type;
        w[3] = value;
        return queued();
    }
    drain();
    return device(guest)->SetTextureStageState(app, cpu, stage, type, value);
}

HRESULT setSamplerState(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD sampler, DWORD type, DWORD value)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(OpSetSamplerState, 4);
        w[0] = guest;
        w[1] = sampler;
        w[2] = type;
        w[3] = value;
        return queued();
    }
    drain();
    return device(guest)->SetSamplerState(app, cpu, sampler, type, value);
}

HRESULT setViewport(WinApplication* app, x86::CPU& cpu, reg32 guest, const DWORD* viewport)
{
    if (deferringDevice(cpu, guest))
    {
        uint32_t* w = put(OpSetViewport, viewport ? 8 : 2);
        w[0] = guest;
        w[1] = viewport ? 1 : 0;
        if (viewport)
            copyWords(w + 2, viewport, 6);
        return queued();
    }
    drain();
    return device(guest)->SetViewport(app, cpu, reinterpret_cast<const D3DVIEWPORT9*>(viewport));
}

HRESULT setFVF(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD fvf)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(OpSetFVF, 2);
        w[0] = guest;
        w[1] = fvf;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    const HRESULT h = device(guest)->SetFVF(app, cpu, fvf);
    refreshBindings();
    return h;
}

HRESULT clear(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD count, const DWORD* rects, DWORD flags,
              DWORD color, float z, DWORD stencil)
{
    const uint32_t words = rects && count ? count * 4 : 0;
    if (deferringDraw(cpu, guest) && words <= MaxArrayFloats)
    {
        uint32_t* w = put(OpClear, 7 + words);
        w[0] = guest;
        w[1] = count;
        w[2] = flags;
        w[3] = color;
        w[4] = bits(z);
        w[5] = stencil;
        w[6] = rects ? 1 : 0;
        if (words)
            copyWords(w + 7, rects, words);
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    if (deferring(cpu))
        fallback();
    drain();
    const HRESULT h = device(guest)->Clear(app, cpu, count, reinterpret_cast<const D3DRECT*>(rects), flags, color, z,
                                           stencil);
    refreshBindings();
    return h;
}

HRESULT beginScene(WinApplication* app, x86::CPU& cpu, reg32 guest)
{
    if (deferringDraw(cpu, guest))
        return D3D_OK;
    drain();
    const HRESULT h = device(guest)->BeginScene(app, cpu);
    refreshBindings();
    return h;
}

HRESULT endScene(WinApplication* app, x86::CPU& cpu, reg32 guest)
{
    sideStopHere();
    return device(guest)->EndScene(app, cpu);
}

HRESULT setRenderTarget(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD index, reg32 surface)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(OpSetRenderTarget, 3);
        w[0] = guest;
        w[1] = index;
        w[2] = surface;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    return device(guest)->SetRenderTarget(app, cpu, index, static_cast<Surface*>(lookup(surface)));
}

HRESULT setDepthStencilSurface(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 surface)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(OpSetDepthStencilSurface, 2);
        w[0] = guest;
        w[1] = surface;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    return device(guest)->SetDepthStencilSurface(app, cpu, static_cast<Surface*>(lookup(surface)));
}

HRESULT drawFrameVertices(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, UINT minIndex, UINT vertices,
                          UINT startIndex, UINT count, const void* data, uint32_t bytes)
{
    const uint32_t words = (bytes + 3) / 4;
    if (deferringDraw(cpu, guest) && words <= MaxRecordWords)
    {
        uint32_t* w = put(OpDrawFrameVertices, 7 + words);
        w[0] = guest;
        w[1] = type;
        w[2] = minIndex;
        w[3] = vertices;
        w[4] = startIndex;
        w[5] = count;
        w[6] = bytes;
        if (words)
        {
            w[6 + words] = 0;
            memcpy(w + 7, data, bytes);
        }
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    if (deferring(cpu))
        fallback();
    drain();
    Device* d = device(guest);
    void* frame = d->frameVertices(app, cpu, bytes);
    if (cpu.terminate)
        return D3D_OK;
    if (frame)
        memcpy(frame, data, bytes);
    const HRESULT h = d->drawIndexedFrameVertices(app, cpu, type, minIndex, vertices, startIndex, count, frame);
    refreshBindings();
    return h;
}

HRESULT present(WinApplication* app, x86::CPU& cpu, reg32 guest, const void* source, const void* dest, reg32 window,
                reg32 dirtyRegion)
{
    sideStopHere();
    if (deferringDraw(cpu, guest) && !s_defer.presentAtOnce)
    {
        // The hook's game work runs here on the game thread; the queue thread's Present skips it.
        runPresentHook(app, cpu);
        Texture::trimKept();
        uint32_t* w = put(OpPresent, 5);
        w[0] = guest;
        w[1] = source ? 1 : 0;
        w[2] = dest ? 1 : 0;
        w[3] = window;
        w[4] = dirtyRegion;
        s_defer.frameOpen = false;
        const HRESULT h = queued();
        publish();
        return h;
    }
    if (deferring(cpu))
        fallback();
    drain();
    const HRESULT h = device(guest)->Present(app, cpu, static_cast<const RECT*>(source),
                                             static_cast<const RECT*>(dest), window, dirtyRegion);
    refreshBindings();
    return h;
}

HRESULT passDrawIndexed(WinApplication* app, x86::CPU& cpu, reg32 effect, UINT pass, reg32 guest, DWORD type,
                        LONG baseVertex, UINT minIndex, UINT vertices, UINT startIndex, UINT count)
{
    if (prod().inWindow && deferringDraw(cpu, guest))
    {
        uint32_t* w = put(OpPassDraw, 9);
        s_defer.stats.compactCalls += 2;
        w[0] = effect;
        w[1] = pass;
        w[2] = guest;
        w[3] = type;
        w[4] = reg32(baseVertex);
        w[5] = minIndex;
        w[6] = vertices;
        w[7] = startIndex;
        w[8] = count;
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    effectPass(app, cpu, effect, pass);
    return drawIndexedPrimitive(app, cpu, guest, type, baseVertex, minIndex, vertices, startIndex, count);
}

// ---- CallGroup ----

CallGroup::CallGroup(WinApplication* app, x86::CPU& cpu)
    :   m_app(app), m_cpu(cpu), m_queued(prod().inWindow && deferring(cpu)), m_bindings(bindingsQueueable()),
        m_device(s_defer.deviceGuest), m_fpscr(prod().fpscr)
{
}

void CallGroup::queue()
{
    if (!m_size)
        return;
    uint32_t* w = put(OpCalls, m_size);
    copyWords(w, m_words, m_size);
    queued();
    s_defer.stats.compactCalls += m_count;
    m_size = 0;
    m_count = 0;
}

HRESULT CallGroup::effectSetIntAtOnce(reg32 effect, reg32 handle, x86::sreg32 value)
{
    queue();
    return effectSetInt(m_app, m_cpu, effect, handle, value);
}

HRESULT CallGroup::effectSetFloatAtOnce(reg32 effect, reg32 handle, float value)
{
    queue();
    return effectSetFloat(m_app, m_cpu, effect, handle, value);
}

HRESULT CallGroup::effectSetVectorAtOnce(reg32 effect, reg32 handle, const float* vector)
{
    queue();
    return effectSetVector(m_app, m_cpu, effect, handle, vector);
}

HRESULT CallGroup::effectSetVectorArrayAtOnce(reg32 effect, reg32 handle, const float* vectors, UINT count)
{
    queue();
    return effectSetVectorArray(m_app, m_cpu, effect, handle, vectors, count);
}

HRESULT CallGroup::effectSetMatrixAtOnce(reg32 effect, reg32 handle, const float* matrix)
{
    queue();
    return effectSetMatrix(m_app, m_cpu, effect, handle, matrix);
}

HRESULT CallGroup::effectSetMatrixProductAtOnce(reg32 effect, reg32 handle, const float* a, const float* b,
                                                const float* c)
{
    queue();
    return effectSetMatrixProduct(m_app, m_cpu, effect, handle, a, b, c);
}

HRESULT CallGroup::effectSetTextureAtOnce(reg32 effect, reg32 handle, reg32 texture)
{
    queue();
    return effectSetTexture(m_app, m_cpu, effect, handle, texture);
}

HRESULT CallGroup::setRenderStateAtOnce(reg32 device, DWORD state, DWORD value)
{
    queue();
    return bridge::setRenderState(m_app, m_cpu, device, state, value);
}

HRESULT CallGroup::setTextureAtOnce(reg32 device, DWORD stage, reg32 texture)
{
    queue();
    return bridge::setTexture(m_app, m_cpu, device, stage, texture);
}

HRESULT CallGroup::setTransformAtOnce(reg32 device, DWORD state, const float* matrix)
{
    queue();
    return bridge::setTransform(m_app, m_cpu, device, state, matrix);
}

HRESULT setTexture(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD stage, reg32 texture)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(MethodSetTexture, 3);
        w[0] = guest;
        w[1] = stage;
        w[2] = texture;
        return queued();
    }
    return setTextureDirect(app, cpu, guest, stage, texture);
}

HRESULT setTextureDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD stage, reg32 texture)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodSetTexture);
        r.word(guest);
        r.word(stage);
        r.word(texture);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetTexture(app, cpu, stage, lookup(texture));
        r.done(h);
        return h;
    }
    return device(guest)->SetTexture(app, cpu, stage, lookup(texture));
}

HRESULT setVertexDeclaration(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 declaration)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(MethodSetVertexDeclaration, 2);
        w[0] = guest;
        w[1] = declaration;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodSetVertexDeclaration);
        r.word(guest);
        r.word(declaration);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetVertexDeclaration(
            app, cpu, static_cast<VertexDeclaration*>(lookup(declaration)));
        r.done(h);
        return h;
    }
    const HRESULT h = device(guest)->SetVertexDeclaration(app, cpu,
                                                          static_cast<VertexDeclaration*>(lookup(declaration)));
    refreshBindings();
    return h;
}

HRESULT setStreamSource(WinApplication* app, x86::CPU& cpu, reg32 guest, UINT stream, reg32 buffer, UINT offset,
                        UINT stride)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(MethodSetStreamSource, 5);
        w[0] = guest;
        w[1] = stream;
        w[2] = buffer;
        w[3] = offset;
        w[4] = stride;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodSetStreamSource);
        r.word(guest);
        r.word(stream);
        r.word(buffer);
        r.word(offset);
        r.word(stride);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetStreamSource(app, cpu, stream, static_cast<Buffer*>(lookup(buffer)),
                                                         offset, stride);
        r.done(h);
        return h;
    }
    const HRESULT h = device(guest)->SetStreamSource(app, cpu, stream, static_cast<Buffer*>(lookup(buffer)), offset,
                                                     stride);
    refreshBindings();
    return h;
}

HRESULT setIndices(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 buffer)
{
    if (deferringBinding(cpu, guest))
    {
        uint32_t* w = put(MethodSetIndices, 2);
        w[0] = guest;
        w[1] = buffer;
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodSetIndices);
        r.word(guest);
        r.word(buffer);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->SetIndices(app, cpu, static_cast<Buffer*>(lookup(buffer)));
        r.done(h);
        return h;
    }
    const HRESULT h = device(guest)->SetIndices(app, cpu, static_cast<Buffer*>(lookup(buffer)));
    refreshBindings();
    return h;
}

HRESULT drawIndexedPrimitive(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, LONG baseVertex,
                             UINT minIndex, UINT vertices, UINT startIndex, UINT count)
{
    if (deferringDraw(cpu, guest))
    {
        uint32_t* w = put(MethodDrawIndexedPrimitive, 7);
        w[0] = guest;
        w[1] = type;
        w[2] = reg32(baseVertex);
        w[3] = minIndex;
        w[4] = vertices;
        w[5] = startIndex;
        w[6] = count;
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    return drawIndexedPrimitiveDirect(app, cpu, guest, type, baseVertex, minIndex, vertices, startIndex, count);
}

HRESULT drawIndexedPrimitiveDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, LONG baseVertex,
                                   UINT minIndex, UINT vertices, UINT startIndex, UINT count)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodDrawIndexedPrimitive);
        r.word(guest);
        r.word(type);
        r.word(reg32(baseVertex));
        r.word(minIndex);
        r.word(vertices);
        r.word(startIndex);
        r.word(count);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->DrawIndexedPrimitive(app, cpu, type, baseVertex, minIndex, vertices,
                                                              startIndex, count);
        r.done(h);
        return h;
    }
    const HRESULT h = device(guest)->DrawIndexedPrimitive(app, cpu, type, baseVertex, minIndex, vertices, startIndex,
                                                          count);
    refreshBindings();
    return h;
}

// DrawPrimitive from the bound vertex buffer: queued like DrawIndexedPrimitive. It used to drain: the HUD map's ~150
// triangle fans a frame (00742df0) waited there for the queue to run empty, 6-10 ms once a frame in races (run
// drainwho3, drained<Device::DrawPrimitive> under native::sub_742df0).
HRESULT drawPrimitive(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, UINT start, UINT count)
{
    if (deferringDraw(cpu, guest))
    {
        uint32_t* w = put(OpDrawPrimitive, 4);
        w[0] = guest;
        w[1] = type;
        w[2] = start;
        w[3] = count;
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    if (deferring(cpu))
        fallback();
    drain();
    const HRESULT h = device(guest)->DrawPrimitive(app, cpu, type, start, count);
    refreshBindings();
    return h;
}

HRESULT drawPrimitiveUP(WinApplication* app, x86::CPU& cpu, reg32 guest, DWORD type, UINT count, const void* data,
                        UINT stride)
{
    const uint32_t bytes = primitiveVertices(type, count) * stride;
    const uint32_t words = (bytes + 3) / 4;
    if (deferringDraw(cpu, guest) && bindingsQueueable() && words <= MaxRecordWords)
    {
        uint32_t* w = put(MethodDrawPrimitiveUP, data ? 5 + words : 5);
        w[0] = guest;
        w[1] = type;
        w[2] = count;
        w[3] = stride;
        w[4] = data ? 1 : 0;
        if (data && words)
        {
            w[4 + words] = 0;
            memcpy(w + 5, data, bytes);
        }
        const HRESULT h = queued();
        publishDraw();
        return h;
    }
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodDrawPrimitiveUP);
        r.word(guest);
        r.word(type);
        r.word(count);
        r.word(stride);
        r.bytes(data, bytes);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = device(guest)->DrawPrimitiveUP(app, cpu, type, count, data, stride);
        r.done(h);
        return h;
    }
    const HRESULT h = device(guest)->DrawPrimitiveUP(app, cpu, type, count, data, stride);
    refreshBindings();
    return h;
}

// ---- Effect ----

HRESULT effectSetInt(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, x86::sreg32 value)
{
    if (deferringEffect(cpu, handle))
    {
        uint32_t* w = put(MethodEffectSetInt, 3);
        w[0] = guest;
        w[1] = handle;
        w[2] = reg32(value);
        return queued();
    }
    return effectSetIntDirect(app, cpu, guest, handle, value);
}

HRESULT effectSetIntDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, x86::sreg32 value)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetInt);
        r.word(guest);
        r.word(handle);
        r.word(reg32(value));
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setInt(app, cpu, guest, handle, value);
        r.done(h);
        return h;
    }
    return effect::setInt(app, cpu, guest, handle, value);
}

HRESULT effectSetFloat(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, float value)
{
    if (deferringEffect(cpu, handle))
    {
        uint32_t* w = put(MethodEffectSetFloat, 3);
        w[0] = guest;
        w[1] = handle;
        w[2] = bits(value);
        return queued();
    }
    return effectSetFloatDirect(app, cpu, guest, handle, value);
}

HRESULT effectSetFloatDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, float value)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetFloat);
        r.word(guest);
        r.word(handle);
        r.word(bits(value));
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setFloat(app, cpu, guest, handle, value);
        r.done(h);
        return h;
    }
    return effect::setFloat(app, cpu, guest, handle, value);
}

HRESULT effectSetVector(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* vector)
{
    if (deferringEffect(cpu, handle))
    {
        uint32_t* w = put(MethodEffectSetVector, vector ? 7 : 3);
        w[0] = guest;
        w[1] = handle;
        w[2] = vector ? 1 : 0;
        if (vector)
            copyWords(w + 3, vector, 4);
        return queued();
    }
    return effectSetVectorDirect(app, cpu, guest, handle, vector);
}

HRESULT effectSetVectorDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* vector)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetVector);
        r.word(guest);
        r.word(handle);
        r.floats(vector, 4);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setVector(app, cpu, guest, handle, vector);
        r.done(h);
        return h;
    }
    return effect::setVector(app, cpu, guest, handle, vector);
}

HRESULT effectSetVectorArray(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* vectors,
                             UINT count)
{
    if (deferringEffect(cpu, handle) && count <= MaxArrayFloats / 4)
    {
        const uint32_t floats = vectors ? count * 4 : 0;
        uint32_t* w = put(MethodEffectSetVectorArray, 4 + floats);
        w[0] = guest;
        w[1] = handle;
        w[2] = count;
        w[3] = vectors ? 1 : 0;
        if (vectors)
            copyWords(w + 4, vectors, floats);
        return queued();
    }
    return effectSetVectorArrayDirect(app, cpu, guest, handle, vectors, count);
}

HRESULT effectSetVectorArrayDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* vectors,
                                   UINT count)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetVectorArray);
        r.word(guest);
        r.word(handle);
        r.word(count);
        r.floats(vectors, count <= 64 ? count * 4 : 256);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setVectorArray(app, cpu, guest, handle, vectors, count);
        r.done(h);
        return h;
    }
    return effect::setVectorArray(app, cpu, guest, handle, vectors, count);
}

HRESULT effectSetMatrix(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* matrix)
{
    if (deferringEffect(cpu, handle))
    {
        uint32_t* w = put(MethodEffectSetMatrix, matrix ? 19 : 3);
        w[0] = guest;
        w[1] = handle;
        w[2] = matrix ? 1 : 0;
        if (matrix)
            copyWords(w + 3, matrix, 16);
        return queued();
    }
    return effectSetMatrixDirect(app, cpu, guest, handle, matrix);
}

HRESULT effectSetMatrixDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* matrix)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetMatrix);
        r.word(guest);
        r.word(handle);
        r.floats(matrix, 16);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setMatrix(app, cpu, guest, handle, matrix);
        r.done(h);
        return h;
    }
    return effect::setMatrix(app, cpu, guest, handle, matrix);
}

HRESULT effectSetMatrixArray(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* matrices,
                             UINT count)
{
    if (deferringEffect(cpu, handle) && count <= MaxArrayFloats / 16)
    {
        const uint32_t floats = matrices ? count * 16 : 0;
        uint32_t* w = put(MethodEffectSetMatrixArray, 4 + floats);
        w[0] = guest;
        w[1] = handle;
        w[2] = count;
        w[3] = matrices ? 1 : 0;
        if (matrices)
            copyWords(w + 4, matrices, floats);
        return queued();
    }
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetMatrixArray);
        r.word(guest);
        r.word(handle);
        r.word(count);
        r.floats(matrices, count <= 16 ? count * 16 : 256);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setMatrixArray(app, cpu, guest, handle, matrices, count);
        r.done(h);
        return h;
    }
    return effect::setMatrixArray(app, cpu, guest, handle, matrices, count);
}

HRESULT effectSetMatrixProduct(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* a,
                               const float* b, const float* c)
{
    const uint32_t count = c ? 3 : 2;
    if (deferringEffect(cpu, handle))
    {
        uint32_t* w = put(OpSetMatrixProduct, 4 + 16 * count);
        w[0] = guest;
        w[1] = handle;
        w[2] = count;
        w[3] = prod().fpscr;
        copyWords(w + 4, a, 16);
        copyWords(w + 20, b, 16);
        if (c)
            copyWords(w + 36, c, 16);
        return queued();
    }
    return effectSetMatrixProductDirect(app, cpu, guest, handle, a, b, c);
}

HRESULT effectSetMatrixProductDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, const float* a,
                                     const float* b, const float* c)
{
    const uint32_t count = c ? 3 : 2;
    if (deferring(cpu))
        fallback();
    drain();
    if (s_anyCapture && s_captureThreads.get().capture)
    {
        float m[16];
        multiply(a, b, m);
        if (c)
            multiply(m, c, m);
        return effectSetMatrix(app, cpu, guest, handle, m);
    }
    const float* matrices[3] = { a, b, c };
    return effect::setProduct(guest, handle, matrices, count, readFpscr());
}

HRESULT effectSetTexture(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, reg32 texture)
{
    if (deferringEffect(cpu, handle) && bindingsQueueable())
    {
        uint32_t* w = put(MethodEffectSetTexture, 3);
        w[0] = guest;
        w[1] = handle;
        w[2] = texture;
        return queued();
    }
    return effectSetTextureDirect(app, cpu, guest, handle, texture);
}

HRESULT effectSetTextureDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, reg32 handle, reg32 texture)
{
    if (deferring(cpu))
        fallback();
    drain();
    if (active())
    {
        Record r(MethodEffectSetTexture);
        r.word(guest);
        r.word(handle);
        r.word(texture);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::setTexture(app, cpu, guest, handle, texture);
        r.done(h);
        return h;
    }
    return effect::setTexture(app, cpu, guest, handle, texture);
}

HRESULT effectBegin(WinApplication* app, x86::CPU& cpu, reg32 guest, UINT* passes, DWORD flags)
{
    if (deferring(cpu))
    {
        const UINT count = passes ? effect::passCount(guest) : 0;
        uint32_t* w = put(MethodEffectBegin, 4);
        w[0] = guest;
        w[1] = passes ? 1 : 0;
        w[2] = flags;
        w[3] = count;
        if (passes)
            *passes = count;
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodEffectBegin);
        r.word(guest);
        r.word(passes ? 1 : 0);
        r.word(flags);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            if (call && passes)
                *passes = call->output;
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::begin(app, cpu, guest, passes, flags);
        r.done(h).output = passes ? *passes : 0;
        return h;
    }
    return effect::begin(app, cpu, guest, passes, flags);
}

HRESULT effectPass(WinApplication* app, x86::CPU& cpu, reg32 guest, UINT pass)
{
    if (deferring(cpu))
    {
        uint32_t* w = put(MethodEffectPass, 2);
        w[0] = guest;
        w[1] = pass;
        return queued();
    }
    return effectPassDirect(app, cpu, guest, pass);
}

HRESULT effectPassDirect(WinApplication* app, x86::CPU& cpu, reg32 guest, UINT pass)
{
    drain();
    if (active())
    {
        Record r(MethodEffectPass);
        r.word(guest);
        r.word(pass);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::pass(app, cpu, guest, pass);
        r.done(h);
        return h;
    }
    return effect::pass(app, cpu, guest, pass);
}

HRESULT effectEnd(WinApplication* app, x86::CPU& cpu, reg32 guest)
{
    if (deferring(cpu))
    {
        put(MethodEffectEnd, 1)[0] = guest;
        return queued();
    }
    drain();
    if (active())
    {
        Record r(MethodEffectEnd);
        r.word(guest);
        if (r.replaying())
        {
            const Capture::Call* call = r.replay();
            return call ? call->result : D3D_OK;
        }
        const HRESULT h = effect::end(app, cpu, guest);
        r.done(h);
        return h;
    }
    return effect::end(app, cpu, guest);
}

// ---- D3DX math ----

void matrixMultiply(const float* a, const float* b, float* out)
{
    multiply(a, b, out);
}

void vec4Transform(const float* v, const float* m, float* out)
{
    float r[4];
    for (int j = 0; j < 4; ++j)
        r[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
    memcpy(out, r, sizeof(r));
}

}

// ---- Guest entries (stdcall: this, then the arguments) ----

namespace guest
{

using bridge::reg32;

namespace
{

inline reg32 arg(const x86::CPU& cpu, uint32_t n)
{
    return rc::ld32(cpu.esp + 4 + 4 * n);
}

template< typename T >
inline const T* pointer(reg32 address)
{
    return address ? reinterpret_cast<const T*>(g_guestBase + address) : nullptr;
}

inline float asFloat(reg32 value)
{
    float f;
    memcpy(&f, &value, 4);
    return f;
}

}

void SetTransform(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setTransform(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<float>(arg(cpu, 2)));
    cpu.esp += 16;
}

void SetMaterial(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setMaterial(app, cpu, arg(cpu, 0), pointer<DWORD>(arg(cpu, 1)));
    cpu.esp += 12;
}

void SetLight(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setLight(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<DWORD>(arg(cpu, 2)));
    cpu.esp += 16;
}

void LightEnable(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::lightEnable(app, cpu, arg(cpu, 0), arg(cpu, 1), BOOL(arg(cpu, 2)));
    cpu.esp += 16;
}

void SetRenderState(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setRenderState(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2));
    cpu.esp += 16;
}

void SetTextureStageState(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setTextureStageState(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2), arg(cpu, 3));
    cpu.esp += 20;
}

void SetSamplerState(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setSamplerState(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2), arg(cpu, 3));
    cpu.esp += 20;
}

void Present(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::present(app, cpu, arg(cpu, 0), pointer<uint8_t>(arg(cpu, 1)), pointer<uint8_t>(arg(cpu, 2)),
                              arg(cpu, 3), arg(cpu, 4));
    cpu.esp += 24;
}

void SetViewport(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setViewport(app, cpu, arg(cpu, 0), pointer<DWORD>(arg(cpu, 1)));
    cpu.esp += 12;
}

void SetFVF(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setFVF(app, cpu, arg(cpu, 0), arg(cpu, 1));
    cpu.esp += 12;
}

void Clear(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::clear(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<DWORD>(arg(cpu, 2)), arg(cpu, 3),
                            arg(cpu, 4), asFloat(arg(cpu, 5)), arg(cpu, 6));
    cpu.esp += 32;
}

void BeginScene(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::beginScene(app, cpu, arg(cpu, 0));
    cpu.esp += 8;
}

void EndScene(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::endScene(app, cpu, arg(cpu, 0));
    cpu.esp += 8;
}

void SetRenderTarget(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setRenderTarget(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2));
    cpu.esp += 16;
}

void SetDepthStencilSurface(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setDepthStencilSurface(app, cpu, arg(cpu, 0), arg(cpu, 1));
    cpu.esp += 12;
}

void SetTexture(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setTexture(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2));
    cpu.esp += 16;
}

void SetVertexDeclaration(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setVertexDeclaration(app, cpu, arg(cpu, 0), arg(cpu, 1));
    cpu.esp += 12;
}

void SetStreamSource(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setStreamSource(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2), arg(cpu, 3), arg(cpu, 4));
    cpu.esp += 24;
}

void SetIndices(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::setIndices(app, cpu, arg(cpu, 0), arg(cpu, 1));
    cpu.esp += 12;
}

void DrawIndexedPrimitive(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::drawIndexedPrimitive(app, cpu, arg(cpu, 0), arg(cpu, 1), LONG(arg(cpu, 2)), arg(cpu, 3),
                                           arg(cpu, 4), arg(cpu, 5), arg(cpu, 6));
    cpu.esp += 32;
}

// Setting d3d_queue_draw_primitive (default on): DrawPrimitive goes to the Direct3D queue like the indexed draws.
void DrawPrimitive(WinApplication* app, x86::CPU& cpu)
{
    static const bool s_queued = pf::Config::getBool("d3d_queue_draw_primitive", true);
    if (!s_queued)
        return drained<&Wrapper<decltype(&Device::DrawPrimitive), &Device::DrawPrimitive>::stdcall>(app, cpu);
    cpu.eax = bridge::drawPrimitive(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2), arg(cpu, 3));
    cpu.esp += 20;
}

void DrawPrimitiveUP(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::drawPrimitiveUP(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2), pointer<uint8_t>(arg(cpu, 3)),
                                      arg(cpu, 4));
    cpu.esp += 24;
}

void EffectSetInt(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetInt(app, cpu, arg(cpu, 0), arg(cpu, 1), x86::sreg32(arg(cpu, 2)));
    cpu.esp += 16;
}

void EffectSetFloat(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetFloat(app, cpu, arg(cpu, 0), arg(cpu, 1), asFloat(arg(cpu, 2)));
    cpu.esp += 16;
}

void EffectSetVector(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetVector(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<float>(arg(cpu, 2)));
    cpu.esp += 16;
}

void EffectSetVectorArray(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetVectorArray(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<float>(arg(cpu, 2)),
                                           arg(cpu, 3));
    cpu.esp += 20;
}

void EffectSetMatrix(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetMatrix(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<float>(arg(cpu, 2)));
    cpu.esp += 16;
}

void EffectSetMatrixArray(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetMatrixArray(app, cpu, arg(cpu, 0), arg(cpu, 1), pointer<float>(arg(cpu, 2)),
                                           arg(cpu, 3));
    cpu.esp += 20;
}

void EffectSetTexture(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectSetTexture(app, cpu, arg(cpu, 0), arg(cpu, 1), arg(cpu, 2));
    cpu.esp += 16;
}

void EffectBegin(WinApplication* app, x86::CPU& cpu)
{
    const reg32 passes = arg(cpu, 1);
    cpu.eax = bridge::effectBegin(app, cpu, arg(cpu, 0),
                                  passes ? reinterpret_cast<UINT*>(g_guestBase + passes) : nullptr, arg(cpu, 2));
    cpu.esp += 16;
}

void EffectPass(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectPass(app, cpu, arg(cpu, 0), arg(cpu, 1));
    cpu.esp += 12;
}

void EffectEnd(WinApplication* app, x86::CPU& cpu)
{
    cpu.eax = bridge::effectEnd(app, cpu, arg(cpu, 0));
    cpu.esp += 8;
}

}

}}
