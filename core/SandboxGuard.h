#ifndef SANDBOX_GUARD_H__
#define SANDBOX_GUARD_H__

// THE LIBC'S OWN EXCEPTION SPECIFICATION: glibc declares these functions
// noexcept (__THROW) and an interposer must match it; bionic (Android)
// declares them without, and must be matched too.
#if defined(__ANDROID__)
#define ETCS_LIBC_NOEXCEPT
#else
#define ETCS_LIBC_NOEXCEPT noexcept
#endif

#include <vector>
#include <map>
#include <algorithm>
#include <cstdint>
#include <string>
#include <mutex>
#include <condition_variable>
#include <iostream>

#ifdef _WIN32
    #include <windows.h>
    #include <winternl.h>
    #include <dbghelp.h>
    #ifdef _MSC_VER
    #pragma comment(lib, "dbghelp.lib")   // MinGW links it by name (ace_manifest _CORE_LIBS)
    #endif
    using NativeHandle = HANDLE;
    #define INVALID_NATIVE_HANDLE INVALID_HANDLE_VALUE
#else
    #include <dlfcn.h>
    #include <fcntl.h>
    #include <unistd.h>
    #include <sys/stat.h>
    #if !defined(__EMSCRIPTEN__)   // the hooks are native-only too, and wasm has no eventfd
    #include <sys/eventfd.h>       // the eventfd hook must follow its C declaration
    #endif
    #include <stdarg.h>
    using NativeHandle = int;
    #define INVALID_NATIVE_HANDLE (-1)
#endif

// SandboxRegistry - Thread-safe resource tracking
namespace ETCS {

struct SandboxRegistry 
{
    static SandboxRegistry& get()
    {
        // NEVER DESTROYED: the hooks run until the very last close(), after
        // static destructors, and a destroyed registry there is a crash at
        // exit. Leaked on purpose, once per process.
        static SandboxRegistry* instance = new SandboxRegistry();
        return *instance;
    }

    // No copying the registry
    SandboxRegistry(const SandboxRegistry&) = delete;
    SandboxRegistry& operator=(const SandboxRegistry&) = delete;

    // ONE RECORD PER OPEN HANDLE: what made it (the call), what it was for (a
    // path, a peer) and when, counted in handles made. A handle the kernel
    // reuses replaces its old entry, so the record never holds one twice.
    struct Held { const char* kind; ::std::string what; uint64_t at; };

    void add(NativeHandle h) { add(h, "fd", ""); }

    void add(NativeHandle h, const char* kind, const ::std::string& what)
    {
        if (h != INVALID_NATIVE_HANDLE)
        {
            ::std::lock_guard<::std::mutex> lock(mtx);
            handles.insert_or_assign(h, Held{ kind ? kind : "fd", what.substr(0, 96), ++seq });
        }
    }

    void remove(NativeHandle h)
    {
        if (h != INVALID_NATIVE_HANDLE)
        {
            ::std::lock_guard<::std::mutex> lock(mtx);
            handles.erase(h);
        }
    }

    // A READ OVER THE RECORD: open handles grouped by kind and origin, most
    // first, with how many handles were made since the oldest of each group.
    ::std::string snapshot(size_t max_lines = 24)
    {
        ::std::lock_guard<::std::mutex> lock(mtx);
        struct G { size_t n = 0; uint64_t oldest = ~0ull; };
        ::std::map<::std::string, G> groups;
        for (const auto& [h, o] : handles)
        {
            G& g = groups[::std::string(o.kind) + " " + o.what];
            ++g.n; if (o.at < g.oldest) g.oldest = o.at;
        }
        ::std::vector<::std::pair<::std::string, G>> v(groups.begin(), groups.end());
        ::std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
        ::std::string out = ::std::to_string(handles.size()) + " open handles, "
                          + ::std::to_string(seq) + " made since start\n";
        for (size_t i = 0; i < v.size() && i < max_lines; ++i)
            out += "  " + ::std::to_string(v[i].second.n) + "  " + v[i].first + "  [oldest made "
                 + ::std::to_string(seq - v[i].second.oldest) + " handles ago]\n";
        return out;
    }

    /*
 * A HANDLE COMING BACK IS A WAKE. Called by the close hooks after the real
 * close, so a waiter woken here finds the handle already free. Whoever ran out
 * of handles (EMFILE) waits for the next release instead of sleeping and
 * asking again: read releases() BEFORE the call that may fail, then
 * await_release_after(that), so a release between the two is not missed.
 */
    uint64_t releases()
    {
        ::std::lock_guard<::std::mutex> lock(mtx);
        return released;
    }
    void note_released()
    {
        {
            ::std::lock_guard<::std::mutex> lock(mtx);
            ++released;
        }
        released_cv.notify_all();
    }
    void await_release_after(uint64_t seen)
    {
        ::std::unique_lock<::std::mutex> lock(mtx);
        released_cv.wait(lock, [&] { return released != seen; });
    }

    SandboxRegistry() = default;
    ~SandboxRegistry() {} // SandboxGuard should always drain before this fires

    ::std::mutex mtx;
    ::std::map<NativeHandle, Held> handles;
    uint64_t seq = 0;
    uint64_t released = 0;
    ::std::condition_variable released_cv;
};

}

#ifdef _WIN32
// --- WINDOWS IAT HOOKING LOGIC ---

typedef HANDLE (WINAPI *CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileW_t OriginalCreateFileW = nullptr;

typedef HANDLE (WINAPI *CreateFileA_t)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileA_t OriginalCreateFileA = nullptr;

typedef BOOL (WINAPI *CloseHandle_t)(HANDLE);
static CloseHandle_t OriginalCloseHandle = nullptr;

BOOL WINAPI HookedCloseHandle(HANDLE h) {
    {
        ::std::lock_guard<::std::mutex> lock(ETCS::SandboxRegistry::get().mtx);
        ETCS::SandboxRegistry::get().handles.erase(h);
    }
    const BOOL ok = OriginalCloseHandle(h);
    ETCS::SandboxRegistry::get().note_released();
    return ok;
}

HANDLE WINAPI HookedCreateFileW(LPCWSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    HANDLE h = OriginalCreateFileW(n, a, s, sa, d, f, t);
    ETCS::SandboxRegistry::get().add(h, "CreateFile", "");
    return h;
}

HANDLE WINAPI HookedCreateFileA(LPCSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
    HANDLE h = OriginalCreateFileA(n, a, s, sa, d, f, t);
    ETCS::SandboxRegistry::get().add(h, "CreateFile", n ? n : "");
    return h;
}

void ApplyIATHook() {
    HMODULE hModule = NULL;
    GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | 
                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                      (LPCTSTR)ApplyIATHook, &hModule);
    
    if (!hModule) return;
    
    ULONG size;
    auto* importDesc = (PIMAGE_IMPORT_DESCRIPTOR)ImageDirectoryEntryToData(
        hModule, TRUE, IMAGE_DIRECTORY_ENTRY_IMPORT, &size);
    
    if (!importDesc) return;
    
    HMODULE hKernel32 = GetModuleHandleA("kernel32.dll");
    if (!hKernel32) return;
    
    PROC procCreateFileW = GetProcAddress(hKernel32, "CreateFileW");
    PROC procCreateFileA = GetProcAddress(hKernel32, "CreateFileA");
    PROC procCloseHandle = GetProcAddress(hKernel32, "CloseHandle");

    while (importDesc->Name) {
        const char* modName = (const char*)((BYTE*)hModule + importDesc->Name);
        if (_stricmp(modName, "kernel32.dll") == 0) {
            auto* thunk = (PIMAGE_THUNK_DATA)((BYTE*)hModule + importDesc->FirstThunk);
            while (thunk->u1.Function) {
                PROC* fnPtr = (PROC*)&thunk->u1.Function;
                
                // Hook CreateFileW
                if (*fnPtr == procCreateFileW && !OriginalCreateFileW) {
                    DWORD oldProtect;
                    VirtualProtect(fnPtr, sizeof(PROC), PAGE_EXECUTE_READWRITE, &oldProtect);
                    OriginalCreateFileW = (CreateFileW_t)(void (*)())*fnPtr;
                    *fnPtr = (PROC)(void (*)())HookedCreateFileW;
                    VirtualProtect(fnPtr, sizeof(PROC), oldProtect, &oldProtect);
                }
                
                // Hook CreateFileA
                if (*fnPtr == procCreateFileA && !OriginalCreateFileA) {
                    DWORD oldProtect;
                    VirtualProtect(fnPtr, sizeof(PROC), PAGE_EXECUTE_READWRITE, &oldProtect);
                    OriginalCreateFileA = (CreateFileA_t)(void (*)())*fnPtr;
                    *fnPtr = (PROC)(void (*)())HookedCreateFileA;
                    VirtualProtect(fnPtr, sizeof(PROC), oldProtect, &oldProtect);
                }
                
                // Hook CloseHandle
                if (*fnPtr == procCloseHandle && !OriginalCloseHandle) {
                    DWORD oldProtect;
                    VirtualProtect(fnPtr, sizeof(PROC), PAGE_EXECUTE_READWRITE, &oldProtect);
                    OriginalCloseHandle = (CloseHandle_t)(void (*)())*fnPtr;
                    *fnPtr = (PROC)(void (*)())HookedCloseHandle;
                    VirtualProtect(fnPtr, sizeof(PROC), oldProtect, &oldProtect);
                }
                
                thunk++;
            }
        }
        importDesc++;
    }
}
#endif

// --- THE GUARD STRUCT ---
//
// CHANGED: was a plain static global (`static SandboxGuard sandbox;` at the
// bottom of this file), constructed at whatever point static init order
// happened to reach it — and, since its own constructor calls
// SandboxRegistry::get() (a SEPARATE, lazily-constructed function-local
// static), the two ended up with an implicit, easy-to-get-wrong relative
// construction/destruction order between them. Now a Meyers singleton like
// every other core subsystem (EventNode, ThreadPool, MemoryArena) — a
// module explicitly calls SandboxGuard::getInstance() once, early, in the
// SAME explicit init chain as those others (see RegisterEventNode,
// ETCS_API.h, and _core_init, DynamicLoader.h), giving predictable
// construction order instead of leaving it to whichever code path happens
// to touch it first.
//
// cleanup() is a NEW, separate, IDEMPOTENT method — the actual teardown
// logic, guarded by cleaned_ so calling it twice (once explicitly from
// Name##_Cleanup(), once more from whatever LATER, ordinary static
// destruction eventually also reaches this object) is always safe, the
// same pattern MemoryArena's isTeardown_ and ThreadPool's is_drained_
// already use. ~SandboxGuard() just calls cleanup() too, so a path that
// never explicitly cleans up (the loader's own instance, relying on
// ordinary process-exit static destruction) still works correctly.
struct SandboxGuard 
{
    static SandboxGuard& getInstance()
    {
        static SandboxGuard instance;
        return instance;
    }

    SandboxGuard(const SandboxGuard&)            = delete;
    SandboxGuard& operator=(const SandboxGuard&) = delete;

    void cleanup()
    {
        bool expected = false;
        if (!cleaned_.compare_exchange_strong(expected, true))
        {
            ETCS_LOG("SandboxGuard", "cleanup() already ran, skipping.");
            return;
        }

        ::std::lock_guard<::std::mutex> lock(ETCS::SandboxRegistry::get().mtx);
        ETCS_LOG("SandboxGuard", "Exiting sandbox guard...");
        for (const auto& [h, held] : ETCS::SandboxRegistry::get().handles) {
            (void)held;
#ifdef _WIN32
            // CloseHandle is safe to call on already-closed or invalid handles
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
#else
            using close_t = int (*)(int);
            static close_t real_close = (close_t)dlsym(RTLD_NEXT, "close");

            // close() returns -1 for invalid fd, which is harmless
            if (h >= 0)
                if (real_close(h) != -1)
                    ETCS_LOG("SandboxGuard:Alert", "Closed hanging FD: " << h);
#endif
        }
        ETCS::SandboxRegistry::get().handles.clear();
    }

    ~SandboxGuard()
    {
        cleanup();
#ifdef _WIN32
        (void)0;
#endif
    }

private:
    SandboxGuard() 
    {
        ETCS::SandboxRegistry::get();
        ETCS_LOG("SandboxGuard", "Initialized sandbox registry...");
#ifdef _WIN32
        ApplyIATHook();
#endif
    }

    ::std::atomic<bool> cleaned_{false};
};

// --- LINUX PROXIES ---
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <sys/epoll.h>
#include <sys/socket.h>
#include <stdarg.h>

int open(const char* pathname, int flags, ...) ETCS_LIBC_NOEXCEPT {
    using open_t = int (*)(const char*, int, mode_t);
    static open_t real_open = (open_t)dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args; va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    int fd = real_open(pathname, flags, mode);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "open", pathname ? pathname : "");
    else return -1;
    ETCS_LOG("SandboxGuard", "open() FD: " << fd << " -> " << pathname);
    return fd;
}

// open64 is its own symbol only in glibc and bionic; musl (OpenWrt) maps
// open64 to open, so a second definition here is a redefinition. __GLIBC__ is
// known by now (<fcntl.h> above brought <features.h>).
#if defined(__GLIBC__) || defined(__BIONIC__)
extern "C" int open64(const char* pathname, int flags, ...) {
    using open64_t = int (*)(const char*, int, mode_t);
    static open64_t real_open64 = (open64_t)dlsym(RTLD_NEXT, "open64");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args; va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    int fd = real_open64(pathname, flags, mode);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "open", pathname ? pathname : "");
    else return -1;
    ETCS_LOG("SandboxGuard", "open64() FD: " << fd << " -> " << pathname);
    return fd;
}
#endif // glibc or bionic: open64

int openat(int dirfd, const char* pathname, int flags, ...) ETCS_LIBC_NOEXCEPT {
    using openat_t = int (*)(int, const char*, int, mode_t);
    static openat_t real_openat = (openat_t)dlsym(RTLD_NEXT, "openat");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args; va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    int fd = real_openat(dirfd, pathname, flags, mode);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "open", pathname ? pathname : "");
    else return -1;
    ETCS_LOG("SandboxGuard", "openat() FD: " << fd << " -> " << pathname);
    return fd;
}

int socket(int domain, int type, int protocol) ETCS_LIBC_NOEXCEPT {
    using real_socket_t = int (*)(int, int, int);
    static real_socket_t real_socket = (real_socket_t)dlsym(RTLD_NEXT, "socket");
    int fd = real_socket(domain, type, protocol);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "socket", "domain " + std::to_string(domain));
    else return -1;
    ETCS_LOG("SandboxGuard", "socket() FD: " << fd);
    return fd;
}

int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen) ETCS_LIBC_NOEXCEPT {
    using real_accept_t = int (*)(int, struct sockaddr*, socklen_t*);
    static real_accept_t real_accept = (real_accept_t)dlsym(RTLD_NEXT, "accept");
    int fd = real_accept(sockfd, addr, addrlen);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "accept", "listener " + std::to_string(sockfd));
    else return -1;
    ETCS_LOG("SandboxGuard", "accept() FD: " << fd << " (from listener: " << sockfd << ")");
    return fd;
}

int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags) ETCS_LIBC_NOEXCEPT {
    using real_accept4_t = int (*)(int, struct sockaddr*, socklen_t*, int);
    static real_accept4_t real_accept4 = (real_accept4_t)dlsym(RTLD_NEXT, "accept4");
    int fd = real_accept4(sockfd, addr, addrlen, flags);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "accept", "listener " + std::to_string(sockfd));
    else return -1;
    ETCS_LOG("SandboxGuard", "accept4() FD: " << fd << " (from listener: " << sockfd << ")");
    return fd;
}

// The handles the guard did not see: pipes, eventfds and dups. Each is
// recorded with its origin like the rest.
int pipe(int fds[2]) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(int[2]);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "pipe");
    const int r = real(fds);
    if (r == 0) { ETCS::SandboxRegistry::get().add(fds[0], "pipe", "read end"); ETCS::SandboxRegistry::get().add(fds[1], "pipe", "write end"); }
    return r;
}
int pipe2(int fds[2], int flags) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(int[2], int);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "pipe2");
    const int r = real(fds, flags);
    if (r == 0) { ETCS::SandboxRegistry::get().add(fds[0], "pipe", "read end"); ETCS::SandboxRegistry::get().add(fds[1], "pipe", "write end"); }
    return r;
}
int eventfd(unsigned int initval, int flags) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(unsigned int, int);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "eventfd");
    const int fd = real(initval, flags);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "eventfd", "");
    return fd;
}
int dup(int oldfd) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(int);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "dup");
    const int fd = real(oldfd);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "dup", "of " + std::to_string(oldfd));
    return fd;
}
// dup2/dup3 onto an open newfd close it first: the record's entry for it is
// replaced, not kept beside the new one.
int dup2(int oldfd, int newfd) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(int, int);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "dup2");
    const int fd = real(oldfd, newfd);
    if (fd != -1 && fd != oldfd) ETCS::SandboxRegistry::get().add(fd, "dup", "of " + std::to_string(oldfd));
    return fd;
}
int dup3(int oldfd, int newfd, int flags) ETCS_LIBC_NOEXCEPT {
    using real_t = int (*)(int, int, int);
    static real_t real = (real_t)dlsym(RTLD_NEXT, "dup3");
    const int fd = real(oldfd, newfd, flags);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd, "dup", "of " + std::to_string(oldfd));
    return fd;
}

int epoll_create(int size) ETCS_LIBC_NOEXCEPT {
    using real_epoll_t = int (*)(int);
    static real_epoll_t real_epoll = (real_epoll_t)dlsym(RTLD_NEXT, "epoll_create");
    int fd = real_epoll(size);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd);
    else return -1;
    ETCS_LOG("SandboxGuard", "epoll_create() FD: " << fd);
    return fd;
}

int epoll_create1(int flags) ETCS_LIBC_NOEXCEPT {
    using real_epoll1_t = int (*)(int);
    static real_epoll1_t real_epoll1 = (real_epoll1_t)dlsym(RTLD_NEXT, "epoll_create1");
    int fd = real_epoll1(flags);
    if (fd != -1) ETCS::SandboxRegistry::get().add(fd);
    ETCS_LOG("SandboxGuard", "epoll_create1() FD: " << fd);
    return fd;
}

int close(int fd) ETCS_LIBC_NOEXCEPT {
    using close_t = int (*)(int);
    static close_t real_close = (close_t)dlsym(RTLD_NEXT, "close");
    ETCS::SandboxRegistry::get().remove(fd);
    ETCS_LOG("SandboxGuard", "close() FD: " << fd);
    const int rc = real_close(fd);
    if (rc == 0) ETCS::SandboxRegistry::get().note_released();
    return rc;
}

#endif

// The old bottom-of-file `static SandboxGuard sandbox;` eager instance is
// gone — construction now happens explicitly via SandboxGuard::getInstance()
// in the same init chain as EventNode/ThreadPool/MemoryArena (see
// RegisterEventNode() in ETCS_API.h for modules, _core_init in
// DynamicLoader.h for the loader), rather than implicitly whenever
// something first happens to touch it.

#endif // SANDBOX_GUARD_H__
