#ifndef LIB_WINAPP_H_
#define LIB_WINAPP_H_

#include    <x86.h>
#include    <cpu.h>
#include    <fpu.h>
#include    <lib/memmap.h>
#include    <census.h>
#include    <atomic>
#include    <cstring>
#include    <initializer_list>
#include    <map>
#include    <string>
#include    <unordered_map>
#include    <vector>

namespace win32
{

class WinApplication;
class Mutex;

typedef void (*MethodPtr)(WinApplication* application, x86::CPU& cpu);

// Host (newlib) heap breakdown: each report appends " name count" pairs; the watchdog logs them every 30 s.
typedef void (*HostReport)(std::string& line);
void addHostReport(HostReport report);

struct Method
{
    std::string name;
    MethodPtr method;
};

// One slot of the dynamic_call table; address 0 marks an empty slot.
struct MethodSlot
{
    x86::reg32  address;
    MethodPtr   method;
};

class GenericResource
{
    friend class WinApplication;
public:
    virtual ~GenericResource();
    x86::reg32 getResourceIndex() const;

protected:
    GenericResource();

    void setResourceIndex(x86::reg32 resourceIndex);

protected:
    x86::reg32  m_resourceIndex;
};

template< typename T >
class Packed
{
public:
    explicit Packed(x86::reg32 value = 0) : m_ptr(value) {}
    operator x86::reg32() const             { return m_ptr; }

private:
    x86::reg32  m_ptr;
};

template< typename T >
struct MemoryAccessor
{
    friend class WinApplication;
private:
    MemoryAccessor(x86::reg8* address) : address(address) {}
    x86::reg8* address;
    x86::reg32 guest() const { return x86::reg32(address - g_guestBase); }
    void seenLoad() const { census::load(guest(), sizeof(T)); }
    void seenStore() const { census::store(guest(), sizeof(T)); }

public:
    MemoryAccessor(const MemoryAccessor& other) = default;
    MemoryAccessor& operator=(const MemoryAccessor& other)
    {
        if (this != &other)
        {
            T value = other;
            seenStore();
            memcpy(address, &value, sizeof(T));
        }
        return *this;
    }
    operator T() const { seenLoad(); T result; memcpy(&result, address, sizeof(T)); return result; }
    MemoryAccessor& operator=(T value) { seenStore(); memcpy(address, &value, sizeof(T)); return *this; }
    T operator-=(T value) { T result = *this; seenStore(); result -= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator+=(T value) { T result = *this; seenStore(); result += value; memcpy(address, &result, sizeof(T)); return result; }
    T operator|=(T value) { T result = *this; seenStore(); result |= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator&=(T value) { T result = *this; seenStore(); result &= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator^=(T value) { T result = *this; seenStore(); result ^= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator>>=(T value) { T result = *this; seenStore(); result >>= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator<<=(T value) { T result = *this; seenStore(); result <<= value; memcpy(address, &result, sizeof(T)); return result; }
    T operator++(int) { T result = *this; seenStore(); T newValue = result; newValue++; memcpy(address, &newValue, sizeof(T)); return result; }
    T operator--(int) { T result = *this; seenStore(); T newValue = result; newValue--; memcpy(address, &newValue, sizeof(T)); return result; }
    T operator++() { T result = *this; seenStore(); T newValue = result; newValue++; memcpy(address, &newValue, sizeof(T)); return newValue; }
    T operator--() { T result = *this; seenStore(); T newValue = result; newValue--; memcpy(address, &newValue, sizeof(T)); return newValue; }
    T* operator&() { return reinterpret_cast<T*>(address); }
};

template<>
struct MemoryAccessor<x86::IEEEf80>
{
    friend class WinApplication;
private:
    MemoryAccessor(x86::reg8* address) : address(address) {}
    x86::reg8* address;

public:
    MemoryAccessor(const MemoryAccessor& other) = default;
    MemoryAccessor& operator=(const MemoryAccessor& other) = delete;
    operator x86::Float() const { x86::IEEEf80Data result; memcpy(&result, address, sizeof(x86::IEEEf80Data)); return double(x86::IEEEf80(result)); }
    operator x86::IEEEf80() const { x86::IEEEf80Data result; memcpy(&result, address, sizeof(x86::IEEEf80Data)); return x86::IEEEf80(result); }
    MemoryAccessor& operator=(x86::Float value) { x86::IEEEf80 f80value(value); memcpy(address, &f80value.data, sizeof(x86::IEEEf80Data)); return *this; }
    MemoryAccessor& operator=(x86::IEEEf80 value) { memcpy(address, &value.data, sizeof(x86::IEEEf80Data)); return *this; }
};

template<>
struct MemoryAccessor<void>
{
    friend class WinApplication;
private:
    MemoryAccessor(x86::reg8* address) : address(address) {}
    x86::reg8* address;

public:
    MemoryAccessor(const MemoryAccessor& other) = default;
    MemoryAccessor& operator=(const MemoryAccessor& other) = delete;
    void* operator&() { return reinterpret_cast<void*>(address); }
};

template<>
struct MemoryAccessor<const void>
{
    friend class WinApplication;
private:
    MemoryAccessor(x86::reg8* address) : address(address) {}
    x86::reg8* address;

public:
    MemoryAccessor(const MemoryAccessor& other) = default;
    MemoryAccessor& operator=(const MemoryAccessor& other) = delete;
    const void* operator&() { return reinterpret_cast<const void*>(address); }
};

class WinApplication
{
public:
    GenericResource* getResource(x86::reg32 resource);
    // False if no resource has the handle.
    bool freeResource(x86::reg32 resource);
    x86::reg32 allocateResource(GenericResource* resource);
    x86::reg32 getAppName() const { return m_appName->getBlockStart(); }
    x86::reg32 getAppNameW() const { return m_appNameW->getBlockStart(); }
    x86::reg32 getEnv() const { return m_env->getBlockStart(); }
    char* getAppNameRaw() { return &getMemory<char>(m_appName->getBlockStart()); }
    // The environment block (GetEnvironmentStrings): "NAME=value" strings. Before guest code runs.
    void setEnvironment(std::initializer_list<const char*> variables);

    template< typename T >
    inline MemoryAccessor<T> getMemory(x86::reg32 address) { return MemoryAccessor<T>{g_guestBase + address}; }

    // Sizes the method table so count methods fill at most a quarter of it (before registering them).
    void reserveMethods(x86::reg32 count);
    void registerMethod(x86::reg32 pointer, Method method);
    // Replaces the method registered at a guest address and returns the previous one. Only before guest code
    // runs: dynamic_call reads the table without a lock.
    MethodPtr replaceMethod(x86::reg32 pointer, MethodPtr method);
    // Registered name of the method at a guest address, or nullptr.
    const char* getMethodName(x86::reg32 address) const;

    // A preempting thread (a timer callback, or a guest thread with a priority above normal, as Windows schedules
    // them) gets the execution lock at the next preemption point of the thread holding it.
    // Runs guest code on the calling host thread with a new thread block and a 1 MB stack: entryPoint is called
    // with the arguments (stdcall, first argument lowest). Returns eax.
    int runThread(x86::CPU& cpu, x86::reg32 entryPoint, std::initializer_list<x86::reg32> arguments = {},
                  bool threadLock = true, bool preempts = false);

    void lockContext(const x86::CPU& cpu);
    void unlockContext(const x86::CPU& cpu);

    // Preemption point for the thread holding the execution lock: if a preempting thread waits for the lock, a
    // thread that does not preempt releases it and queues again. Every dynamic_call is one.
    inline void allowPreemption(const x86::CPU& cpu)
    {
        if (__builtin_expect(m_preemptWaiters.load(std::memory_order_relaxed) != 0, 0))
            yieldContext(cpu);
    }

    void terminate();
    // Called per Present: starts the stall watchdog, which logs the lock holder's guest stack after 8 s without one.
    void noteFrame();

    // One guest thread may run without the execution lock (Carbon's EA audio thread, as on PC in parallel with the
    // game; its own locks are imports). Its calls to anything but recompiled code in [textBegin, textEnd) (imports,
    // COM / Direct3D methods, foreign code such as audio-bank routines) take the lock for their duration.
    // threadBlock: the thread's fs block, 0 to end the mode; set by that thread, which then drops the lock itself.
    void setGuestText(x86::reg32 begin, x86::reg32 end) { m_textBegin = begin; m_textEnd = end; }
    // Unlocked threads (the EA audio thread, the overlap's helper threads): a word in each guest thread block
    // (teb::Unlocked) marks them, so any number of threads may run guest code without the execution lock.
    static constexpr x86::reg32 UnlockedFlagOffset = 0xfe8;    // teb::Unlocked
    void setUnlocked(x86::reg32 threadBlock, bool unlocked)
    {
        getMemory<x86::reg32>(threadBlock + UnlockedFlagOffset) = unlocked ? 1 : 0;
        std::atomic_thread_fence(std::memory_order_release);
    }
    bool isUnlockedThread(const x86::CPU& cpu)
    {
        return getMemory<x86::reg32>(cpu.efs + UnlockedFlagOffset) != 0;
    }
    // True when the calling thread holds the execution lock (false only for the unlocked thread outside its locked
    // calls). Functions that block release the lock only when they hold it.
    bool holdsContext(const x86::CPU& cpu);
    // How often the owner of the execution lock holds it (0: nobody); meaningful on the owner's thread.
    int contextDepth() const { return m_contextDepth; }
    // A runtime method the unlocked thread runs without taking the execution lock (Carbon's audio-bank routines:
    // native translations working on the audio thread's own data, like the rest of that thread). It must take the
    // lock itself (takeContext) for anything else.
    void setLockFreeMethod(MethodPtr method) { m_lockFreeMethod = method; }
    // Direct3D methods (IDirect3D*, ID3DX*, d3d9 / d3dx9 imports) called through lockedCall go to the gate first
    // (display_thread.cpp overlap): true when it ran the method.
    using CallGate = bool (*)(WinApplication* app, x86::CPU& cpu, MethodPtr method, x86::reg32 address);
    void setD3dGate(CallGate gate) { m_d3dGate = gate; }
    // For runtime code on the unlocked thread: takes the execution lock unless the thread holds it; true if taken,
    // then releaseContext gives it back.
    bool takeContext(x86::CPU& cpu);
    void releaseContext(x86::CPU& cpu);

public:
    inline void dynamic_call(uint32_t address, x86::CPU& cpu)
    {
        if (__builtin_expect(getMemory<x86::reg32>(cpu.efs + UnlockedFlagOffset) != 0, 0)
            && (address < m_textBegin || address >= m_textEnd))
        {
            lockedCall(address, cpu);
            return;
        }
        allowPreemption(cpu);
        // Linear probing leaves most displaced methods in the next slot; the table ends with an empty one.
        const MethodSlot* slot = &m_methodSlots[methodSlot(address)];
        const MethodPtr method = slot[0].address == address ? slot[0].method
                               : slot[1].address == address ? slot[1].method : findMethod(address);
        method(this, cpu);
    }

protected:
    WinApplication(const char* appName, x86::reg32 baseAddress, const std::vector<Section>& sections);
    ~WinApplication();

    x86::reg32 allocateResourceFixed(GenericResource *resource, x86::reg32 fixedHandle);

private:
    static constexpr x86::reg32 MethodHashMultiplier = 0x9e3779b1u;

    // Home slot: the top bits of a multiplicative hash.
    x86::reg32 methodSlot(x86::reg32 address) const { return (address * MethodHashMultiplier) >> m_methodShift; }
    // Probes past the home slot; logs and traps if nothing is registered at the address.
    MethodPtr findMethod(x86::reg32 address) const __attribute__((cold));
    void insertMethod(x86::reg32 address, MethodPtr method);
    void growMethodTable();
    x86::reg32 methodSlotCount() const { return x86::reg32(m_methodSlots.size()) - 1; }
    void yieldContext(const x86::CPU& cpu) __attribute__((cold));
    // dynamic_call of the unlocked thread to runtime code: with the execution lock, unless it holds it already.
    void lockedCall(x86::reg32 address, x86::CPU& cpu) __attribute__((noinline));

private:
    // The unlocked threads' runtime targets and whether they run without the execution lock (lockFreeName); new
    // entries are added under a lock in winapp.cpp, read without one (an entry is complete before the count grows).
    // method: the import's method, kept for lock-free and Direct3D targets (imports, never replaced), else null.
    struct LockFreeEntry { x86::reg32 address; bool lockFree; bool d3d; MethodPtr method; };
    LockFreeEntry                           m_lockFree[512];
    unsigned                                m_lockFreeCount = 0;
    uint16_t                                m_lockFreeCache[256] = {}; // direct-mapped index into m_lockFree
    MethodPtr                               m_lockFreeMethod = nullptr;
    CallGate                                m_d3dGate = nullptr;
    LockFreeEntry classifyTarget(x86::reg32 address);
    x86::reg32                              m_textBegin = 0;
    x86::reg32                              m_textEnd = 0;
    MemMap*                                 m_appName;
    MemMap*                                 m_appNameW;
    MemMap*                                 m_env;
    std::map<x86::reg32, GenericResource*>  m_resources;
    Mutex*                                  m_executionContext;
    std::atomic<int>                        m_preemptWaiters;   // preempting threads waiting for the lock
    int                                     m_contextDepth;     // lock count of the execution context owner
    Mutex*                                  m_resourceContext;
    // Open addressing with linear probing; power-of-two size, at most half full, and one more empty slot.
    std::vector<MethodSlot>                 m_methodSlots;
    x86::reg32                              m_methodShift;  // 32 - log2(methodSlotCount())
    std::unordered_map<x86::reg32, std::string> m_methodNames;

protected:
    x86::CPU                                m_cpu;
};

class LockContext
{
public:
    LockContext(WinApplication& app, const x86::CPU& cpu)
        :   m_application(app)
        ,   m_cpu(cpu)
    {
        m_application.lockContext(cpu);
    }
    ~LockContext()
    {
        m_application.unlockContext(m_cpu);
    }
private:
    WinApplication& m_application;
    const x86::CPU& m_cpu;
};

}

#endif
