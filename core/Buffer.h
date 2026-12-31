#ifndef TBUFFER_H__
#define TBUFFER_H__

#include <iostream>
#include <csignal>
#include <charconv>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <functional>
#include <cstring>
#include <fstream>
#include <mutex>
#include <new>
#include <sys/stat.h>
#include <sstream>
#include <type_traits>
#include <iomanip>
#include <cassert> 

#include "ETCS_API.h"
#include "Log.h"


#ifdef _WIN32
    #include <windows.h>
    // GetModuleHandleEx is the Windows equivalent of dladdr
#else
    #include <dlfcn.h>
#endif
#if defined(__EMSCRIPTEN__)
    #include <emscripten/console.h>
#endif


inline ::std::string getCurrentModulePath() {
#if defined(__EMSCRIPTEN__)
    /*
     * One name for the whole image, because in the browser there IS one image.
     *
     * dladdr resolves through the dynamic linker's record of which .so a symbol
     * came from, and under emscripten every module shares the loader's address
     * space and its EventNode -- so there is no per-module file to name and the
     * lookup has nothing to answer with. It would return the not-found string,
     * which would then prefix every log line in the page.
     */
    return "WASM";
#elif defined(ETCS_MODULE_NAME) && !defined(ETCS_LOADER)
    /*
     * A module is loaded from a sealed copy (/proc/self/fd/N, core/Trust.h), so
     * the dynamic linker's path for it names a descriptor, not the module.
     */
    return ETCS_MODULE_NAME DL_EXTENSION;
#elif defined(_WIN32)
    char path[MAX_PATH];
    HMODULE hm = NULL;
    // Get the handle of the module containing THIS function
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | 
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&getCurrentModulePath, &hm)) {
        GetModuleFileNameA(hm, path, sizeof(path));
        return ::std::string(path);
    }
#else
    Dl_info info;
    if (dladdr((void*)getCurrentModulePath, &info) && info.dli_fname) {
        return ::std::string(info.dli_fname);
    }
#endif
    return "unknown_current_module_path";
}

#ifndef _WIN32
/*
 * AN IMAGE'S LOG FILE, one for every thread that logs through that image.
 *
 * NOT A thread_local STREAM. A thread_local with a destructor keeps its library
 * mapped until the thread ends, and the thread that unloads the modules logs
 * through each of them. dlclose then unmaps nothing: the statics stay as _Cleanup
 * left them, and the next load of that module gets them back, its lists empty.
 *
 * Shared without a lock of ours: a line comes whole (ETCS_LOG_LINE) and is one
 * fwrite on an unbuffered FILE opened to append, so one write().
 */
class AppendLineBuf : public ::std::streambuf
{
    ::std::string         path_;
    ::std::atomic<FILE*>  file_{nullptr};
    ::std::atomic<bool>   closed_{false};
    FILE* open() const
    {
        FILE* f = ::std::fopen(path_.c_str(), "ae");
        if (f) ::std::setvbuf(f, nullptr, _IONBF, 0);
        return f;
    }
    FILE* file()
    {
        FILE* f = file_.load(::std::memory_order_acquire);
        if (f) return f;
        FILE* mine = open();
        if (!mine) return nullptr;
        if (file_.compare_exchange_strong(f, mine, ::std::memory_order_acq_rel)) return mine;
        ::std::fclose(mine);
        return f;
    }
protected:
    int_type overflow(int_type c) override
    {
        const char ch = traits_type::to_char_type(c);
        return xsputn(&ch, 1) == 1 ? traits_type::not_eof(c) : traits_type::eof();
    }
    ::std::streamsize xsputn(const char* s, ::std::streamsize n) override
    {
        const bool once = closed_.load(::std::memory_order_acquire);
        FILE* f = once ? open() : file();
        if (!f) return 0;
        const ::std::streamsize out = ::std::streamsize(::std::fwrite(s, 1, size_t(n), f));
        if (once) ::std::fclose(f);
        return out;
    }
public:
    explicit AppendLineBuf(::std::string path) : path_(::std::move(path)) {}
    bool is_open() { return file() != nullptr; }
    // With the image's statics. A static that goes after this one still logs: such
    // a line opens the file for itself and leaves nothing open behind the image.
    void close()
    {
        closed_.store(true, ::std::memory_order_release);
        if (FILE* f = file_.exchange(nullptr, ::std::memory_order_acq_rel)) ::std::fclose(f);
    }
};

struct AppendLog : ::std::ostream
{
    AppendLineBuf buf;
    explicit AppendLog(::std::string path) : ::std::ostream(nullptr), buf(::std::move(path)) { rdbuf(&buf); }
};
#endif

#ifdef _WIN32
/*
 * WINDOWS KEEPS A THREAD'S LOG DIFFERENTLY, for two reasons.
 *
 * The CRT's append is a seek and then a write, so two threads' lines can land
 * on the same offset and one is lost. Here a line is one WriteFile on a
 * FILE_APPEND_DATA handle, taken in turn (sync).
 *
 * A thread_local std::ofstream corrupts the heap when its thread ends under
 * MinGW's winpthreads (a fifteen-line program does it). So the stream is a
 * plain thread_local pointer, and a fiber-local slot's callback deletes it as
 * the thread ends.
 */
class AppendLineBuf : public ::std::streambuf
{
    HANDLE      h_;
    ::std::string pending_;
protected:
    int_type overflow(int_type c) override
    {
        if (!traits_type::eq_int_type(c, traits_type::eof())) pending_.push_back(traits_type::to_char_type(c));
        return traits_type::not_eof(c);
    }
    ::std::streamsize xsputn(const char* s, ::std::streamsize n) override { pending_.append(s, size_t(n)); return n; }
    int sync() override
    {
        // The kernel's append is whole only on a local disk, and Wine's not
        // even there: an image's threads take turns (one image, one file).
        static ::std::mutex& turn = *new ::std::mutex;
        ::std::lock_guard<::std::mutex> g(turn);
        DWORD put = 0;
        const bool ok = pending_.empty() || WriteFile(h_, pending_.data(), DWORD(pending_.size()), &put, nullptr);
        pending_.clear();
        return ok ? 0 : -1;
    }
public:
    explicit AppendLineBuf(HANDLE h) : h_(h) {}
    ~AppendLineBuf() override { sync(); CloseHandle(h_); }
};

struct AppendLog : ::std::ostream
{
    AppendLineBuf buf;
    explicit AppendLog(HANDLE h) : ::std::ostream(nullptr), buf(h) { rdbuf(&buf); }
};

inline void WINAPI dropModuleLog(void* log) { delete static_cast<AppendLog*>(log); }
#endif

#if defined(__EMSCRIPTEN__)
// A page has no directory anyone could read a file from. Its file is the
// browser's own log, one entry a line, written from the thread that logs.
class ConsoleLineBuf : public ::std::streambuf
{
    ::std::string pending_;
protected:
    int_type overflow(int_type c) override
    {
        if (!traits_type::eq_int_type(c, traits_type::eof())) pending_.push_back(traits_type::to_char_type(c));
        return traits_type::not_eof(c);
    }
    ::std::streamsize xsputn(const char* s, ::std::streamsize n) override { pending_.append(s, size_t(n)); return n; }
    int sync() override
    {
        while (!pending_.empty() && pending_.back() == '\n') pending_.pop_back();
        if (!pending_.empty()) emscripten_console_log(pending_.c_str());
        pending_.clear();
        return 0;
    }
};

inline ::std::ostream& getModuleLog()
{
    static thread_local ConsoleLineBuf buf;
    static thread_local ::std::ostream log(&buf);
    return log;
}
#else
#ifdef _WIN32
inline ::std::ostream& getModuleLog()
#else
inline ::std::ostream& getModuleLog()
#endif
{
#ifdef _WIN32
    static const DWORD slot = FlsAlloc(dropModuleLog);
    static thread_local AppendLog* s_log = nullptr;
    if (!s_log)
#else
    // Its own room, and never destroyed: the image's other statics still log as
    // they go. Only its file is let go of with them.
    alignas(AppendLog) static unsigned char room[sizeof(AppendLog)];
    static AppendLog& s_log = *[]
#endif
    {
        ::std::string fullPath = getCurrentModulePath();
        size_t slash = fullPath.find_last_of("/\\");
        ::std::string name = (slash != ::std::string::npos) ? fullPath.substr(slash + 1) : fullPath;
        size_t dot = name.rfind('.');
        if (dot != ::std::string::npos) name = name.substr(0, dot);

#ifdef _WIN32
        CreateDirectoryA("logs", nullptr); // no-op if exists
#else
        mkdir("logs", 0755); // no-op if exists
        // needs #include <sys/stat.h>
#endif

        ::std::string logPath = "logs/" + name + ".log";
#ifdef _WIN32
        HANDLE h = CreateFileA(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            ::std::cerr << "ETCS_LOG: failed to open log file: " << logPath << "\n";
            return ::std::cerr;
        }
        s_log = new AppendLog(h);
        if (slot != FLS_OUT_OF_INDEXES) FlsSetValue(slot, s_log);
    }
    return *s_log;
#else
        AppendLog* log = new (room) AppendLog(logPath);
        if (!log->buf.is_open())
            ::std::cerr << "ETCS_LOG: failed to open log file: " << logPath << "\n";
        return log;
    }();
    static struct Last { AppendLog& log; ~Last() { log.buf.close(); } } last{ s_log };
    return s_log;
#endif
}
#endif

namespace ETCS
{ 

class Entity; // forward declared, include entity or context header wherever you define your dictionary
class TagManager;
struct Module;
struct WorkBundle;
struct ModuleBundle;



// this is a primitive version, eventually overflow to a shared page managed by the tag manager will be implemented
template <size_t N>
struct alignas(8) TBuffer  // C-style TBuffer struct, cross DLL info transfer
{
    char buf[N];
    static constexpr size_t bufsize = N;
    size_t written;
    size_t read_offset;
    
    TBuffer() : written(0), read_offset(0)
    {
        ::std::memset(buf, 0, bufsize); 
    }
    
    // Constructor for ::std::string
    TBuffer(const ::std::string& input) : written(0), read_offset(0) {
        ::std::memset(buf, 0, bufsize);
        this->writeString(input.c_str());
    }

    // ctor for c string
    TBuffer(const char* input) : written(0), read_offset(0) {
        ::std::memset(buf, 0, bufsize);
        if (input) this->writeString(input);
    }
    
    TBuffer(const TBuffer&) = default; // Explicitly allow copying (since its just a bytes wrapper)
    TBuffer(TBuffer&&) noexcept = default; // same for move
    TBuffer& operator=(const TBuffer& other) = default;
    TBuffer& operator=(TBuffer&&) noexcept = default;
    
    operator const char*() const 
    {
        // byte mode doesn't keep these in sync
        assert((written < bufsize && ::std::strlen(buf) == written)
               && "TBuffer: string view taken on raw/packed content");
        return buf;
    }
    
    operator bool() const {
        return written != 0;
    }

    void reset() 
    {
        written = 0;
        read_offset = 0;
        if (bufsize > 0) buf[0] = '\0';
    }
    
    void clear() 
    {
        written = 0;
        read_offset = 0;
        ::std::memset(buf, 0, bufsize); 
    }   // clear completely, config data leakage is bad when explicitly disallowed
    
    ::std::string toString() const 
    {   // Convert TBuffer content to ::std::string
        if (written == 0) return "";
        return ::std::string(buf, written);
    }
    
    ::std::string restAsString() const 
    {   // Convert TBuffer content to ::std::string
        if (written == 0) return "";
        return ::std::string(buf + read_offset, written - read_offset);
    }
    
    const char* c_str() const { return buf; }

    bool operator<(const TBuffer& other) const 
    {
        const size_t common = written < other.written ? written : other.written;
        const int cmp = (common == 0) ? 0 : ::std::memcmp(buf, other.buf, common);
        if (cmp != 0) return cmp < 0;
        return written < other.written;
    }

    bool operator==(const TBuffer& other) const
    {
        return written == other.written
            && (written == 0 || ::std::memcmp(buf, other.buf, written) == 0);
    }
    
    bool operator!=(const TBuffer& other) const
    {
        return !(*this == other);
    }
    
    bool writeRaw(const void* data, size_t len)
    {
        if (written + len > bufsize)
        {
            ETCS_LOG("TBuffer", "writeRaw truncated: attempted " << len
                     << " more bytes onto " << written << " already written, capacity "
                     << bufsize << " (TBuffer<" << N << ">)");
            return false;
        }
        ::std::memcpy(buf + written, data, len);
        written += len;
        // Maintain the string-side invariant (buf[written] == '\0'
        // whenever there is room) so c_str()/operator const char*/
        // ostream<< read the CURRENT extent instead of stale bytes from
        // whatever was written before. This costs no capacity: a
        // raw fill may use all N bytes, in which case there is no
        // terminator -- exactly like the string writers at their own
        // limit.
        if (written < bufsize) buf[written] = '\0';
        return true;
    }

    bool readRaw(void* data, size_t len)
    {
        if (read_offset + len > written) return false;
        ::std::memcpy(data, buf + read_offset, len);
        read_offset += len;
        return true;
    }

    // strips comma seperation
    bool writeStringSanitized(const char* input) 
    {
        char temp[N];
        size_t i = 0;
        for (; input[i] != '\0' && i < N - 1; ++i) 
        {
            // Replace commas with spaces, skip extra whitespace
            if (input[i] == ',') temp[i] = ' ';
            else temp[i] = input[i];
        }
        // If the loop stopped because it hit the N-1 bound rather than
        // input's own null terminator, input was longer than this buffer
        // can hold — temp[] is already silently clipped at this point
        // (before writeString() below is even called), so writeString's
        // own truncation check would never fire for this specific case.
        // Flag it here instead, where the actual clip happened.
        if (input[i] != '\0')
        {
            ETCS_LOG("TBuffer", "writeStringSanitized truncated: input exceeds capacity "
                     << bufsize << " (TBuffer<" << N << ">)");
        }
        temp[i] = '\0';
        return this->writeString(temp);
    }
    
    bool writeString(const char* str)
    {
        reset();
        size_t str_len = ::std::strlen(str);
        if (str_len + 1 > bufsize)
        {
            ETCS_LOG("TBuffer", "writeString truncated: string length " << str_len
                     << " exceeds capacity " << bufsize << " (TBuffer<" << N << ">)");
            return false;
        }
        
        ::std::memcpy(buf, str, str_len);
        written = str_len;
        
        buf[written] = '\0'; 
        return true;
    }

    bool writeString(const char* str, size_t len)
    {
        if (written + len + 1 > bufsize)
        {
            ETCS_LOG("TBuffer", "writeString truncated: attempted " << len
                     << " more bytes onto " << written << " already written, capacity "
                     << bufsize << " (TBuffer<" << N << ">)");
            return false;
        }
        ::std::memcpy(buf + written, str, len);
        written += len;
        buf[written] = '\0';
        return true;
    }

    bool write(const char* str)
    {
        size_t str_len = ::std::strlen(str);
        if (written + str_len + 1 > bufsize)
        {
            ETCS_LOG("TBuffer", "write truncated: attempted \"" << str
                     << "\" (" << str_len << " bytes) onto " << written
                     << " already written, capacity " << bufsize << " (TBuffer<" << N << ">)");
            return false;
        }

        ::std::memcpy(buf + written, str, str_len);
        written += str_len;
        
        buf[written] = '\0'; 
        return true;
    }
};

using Buffer  = TBuffer<MAX_TAG_BUFFER_SIZE>;
using LBuffer = TBuffer<MAX_LMAX_BUFFER_SIZE>;

// BBuffer — dedicated instance for cross-ABI-boundary manifest transport
// (TagName_List / module tag discovery, see discoverActions/discoverTags
// in DynamicLoader.h). Same reasoning as LBuffer's dedicated sizing for
// LMAX input queues: this traffic has a different shape than ordinary
// Buffer usage (it scales with action/tag COUNT, not with any single
// item's size), so it gets its own instance rather than stretching the
// general-purpose Buffer to cover a case it wasn't sized for. See
// MAX_BOUNDARY_BUFFER_SIZE in ETCS_API.h for the sizing rationale.
using BBuffer = TBuffer<MAX_BOUNDARY_BUFFER_SIZE>;

// MBuffer — MirrorBuffer's own stream transport (packConsumer/
// packProducer/unpack). Never seen by end-user work-function bodies --
// those still receive a plain Buffer, extracted via
// MirrorBuffer::getConfig() inside the macro-generated trampoline before
// the developer's own code ever runs.
using MBuffer = TBuffer<MAX_MIRROR_TRANSPORT_SIZE>;

// for network usages, 8kb stack buffer.
using NBuffer = TBuffer<ETCS_NETWORK_MAX_HEADER_SIZE>;

// Every TBuffer crosses DSO and ring boundaries by memcpy, and a Bit rides one as
// its words. A non-trivial member would stop that being a copy without a word.
static_assert(::std::is_trivially_copyable_v<Buffer>,  "Buffer must stay trivially copyable");
static_assert(::std::is_trivially_copyable_v<LBuffer>, "LBuffer must stay trivially copyable");
static_assert(::std::is_trivially_copyable_v<BBuffer>, "BBuffer must stay trivially copyable");
static_assert(::std::is_trivially_copyable_v<MBuffer>, "MBuffer must stay trivially copyable");
static_assert(::std::is_trivially_copyable_v<NBuffer>, "NBuffer must stay trivially copyable");

template<size_t N, typename T>
inline TBuffer<N>& operator>>(TBuffer<N>& b, T& val) 
{
    if (b.read_offset >= b.written) return b;

    const char* start = b.buf + b.read_offset;
    const char* end = b.buf + b.written;

    // Direct byte-to-primitive conversion. Floating from_chars came to libc++ only in LLVM 20, after the
    // Android NDK's: there a float is parsed by strtod from a bounded copy, with the same result shape.
#if defined(_LIBCPP_VERSION) && _LIBCPP_VERSION < 200000
    ::std::from_chars_result fr{ start, ::std::errc::invalid_argument };
    if constexpr (::std::is_floating_point_v<T>)
    {
        char tmp[64]; const size_t n = ::std::min<size_t>(static_cast<size_t>(end - start), sizeof tmp - 1);
        ::std::memcpy(tmp, start, n); tmp[n] = 0;
        char* stop = nullptr; errno = 0;
        const long double v = ::std::strtold(tmp, &stop);
        if (stop != tmp) { val = static_cast<T>(v); fr = { start + (stop - tmp), errno == ERANGE ? ::std::errc::result_out_of_range : ::std::errc() }; }
    }
    else fr = ::std::from_chars(start, end, val);
    auto [ptr, ec] = fr;
#else
    auto [ptr, ec] = ::std::from_chars(start, end, val);
#endif

    if (ec == ::std::errc())
        b.read_offset = static_cast<size_t>(ptr - b.buf);
    else 
        while (b.read_offset < b.written && b.buf[b.read_offset] != ' ' && b.buf[b.read_offset] != ',')
            b.read_offset++;

    // Always skip trailing delimiters to prime the NEXT extraction
    while (b.read_offset < b.written && (b.buf[b.read_offset] == ' ' || b.buf[b.read_offset] == ','))
        b.read_offset++;

    return b;
}

template<size_t N, size_t M>
inline TBuffer<N>& operator>>(TBuffer<N>& src, TBuffer<M>& dest)
{   // Move the REMAINING bytes (from read_offset) into dest, as bytes.
    // Not from the START of src, so tokens already extracted are not
    // delivered again; and through writeRaw(), not write(), which is
    // strlen-bounded and would truncate the copy at the first embedded
    // NUL.
    //
    // src is CONSUMED (read_offset advanced to written), matching every
    // other >> extractor and the "move" above. No trailing space
    // is appended: this is a byte move, and extraction from dest is
    // delimiter-skipping and bounded by written either way.
    if (src.read_offset < src.written)
        dest.writeRaw(src.buf + src.read_offset, src.written - src.read_offset);
    src.read_offset = src.written;
    return src;
}

template<size_t N>
inline TBuffer<N>& operator>>(TBuffer<N>& b, ::std::string& val) 
{
    if (b.read_offset >= b.written) 
    {
        val.clear();
        return b;
    }

    const char* start = b.buf + b.read_offset;
    const char* end = b.buf + b.written;
    
    char quote = *start;
    bool is_quoted = (quote == '"' || quote == '\'');

    if (is_quoted) 
    {
        val.clear();
        const char* current = start + 1; // Skip opening quote

        while (current < end) 
        {
            if (*current == '\\') 
            {
                // Escape logic: if there's a character after the backslash, take it literally
                if (++current < end) 
                {
                    val.push_back(*current);
                    current++;
                }
            } 
            else if (*current == quote) 
            {
                // Found matching closing quote
                current++; // Move past it
                break;
            } 
            else 
            {
                val.push_back(*current);
                current++;
            }
        }
        b.read_offset = static_cast<size_t>(current - b.buf);
    }
    else 
    {
        // Standard delimiter-based extraction (no escaping in unquoted tokens)
        const char* current = start;
        while (current < end && *current != ' ' && *current != ',') current++;
        val.assign(start, static_cast<size_t>(current - start));
        b.read_offset = static_cast<size_t>(current - b.buf);
    }

    // Skip trailing delimiters so the NEXT extraction is primed
    while (b.read_offset < b.written && (b.buf[b.read_offset] == ' ' || b.buf[b.read_offset] == ',')) b.read_offset++;
    return b;
}

template<size_t N>
inline TBuffer<N>& operator>>(TBuffer<N>& buf, bool& val) 
{
    int temp = 0;
    buf >> temp;
    val = (temp != 0);
    return buf;
}

template<size_t N>
inline ::std::istream& operator>>(::std::istream& is, ETCS::TBuffer<N>& b)
{
    ::std::string temp;
    if (is >> temp) {
        b.writeString(temp.c_str());
    }
    return is;
}

template<size_t N, typename T>
inline TBuffer<N>& operator<<(TBuffer<N>& b, const T& val) 
{
    if (b.written >= N - 1) return b;

    char* start = b.buf + b.written;
    char* end = b.buf + N - 1;

    auto [ptr, ec] = ::std::to_chars(start, end, val);

    if (ec == ::std::errc()) 
    {
        b.written = static_cast<size_t>(ptr - b.buf);
        if (b.written < N - 1) b.buf[b.written++] = ' ';
        b.buf[b.written] = '\0'; // Explicit, safe termination
    }
    return b;
}

template<size_t N>
inline TBuffer<N>& operator<<(TBuffer<N>& b, const ::std::string& val) 
{
    // Need room for quotes, potential escapes, space, and null terminator
    if (b.written >= N - 4) return b;

    b.buf[b.written++] = '"'; // Open the string token

    for (char c : val) 
    {
        // Safety check to ensure we don't overflow during escaping
        if (b.written >= N - 3) break; 
        
        if (c == '"' || c == '\\') 
        {
            b.buf[b.written++] = '\\'; // Escape internal quotes and backslashes
        }
        b.buf[b.written++] = c;
    }

    b.buf[b.written++] = '"'; // Close the string token
    
    // Inject the trailing space delimiter
    if (b.written < N - 1) 
    {
        b.buf[b.written++] = ' '; 
    }
    
    b.buf[b.written] = '\0';
    
    return b;
}

template<size_t N>
inline TBuffer<N>& operator<<(TBuffer<N>& buf, const bool& val) {
    // Manually write '1' or '0' (or "true"/"false") to your TBuffer
    return buf << (val ? 1 : 0); 
}

// Overload for piping one TBuffer into another (Append operation)
template<size_t N, size_t M>
inline TBuffer<N>& operator<<(TBuffer<N>& b, const TBuffer<M>& val) 
{
    // Append the WRITTEN prefix as bytes: a c_str() route would be
    // strlen-bounded and silently drop everything past an embedded
    // NUL. The trailing space stays -- every token-forming << appends
    // its own delimiter, so dropping it would merge this buffer's first
    // token into the previous one's tail.
    b.writeRaw(val.buf, val.written);
    
    // Maintain your delimiter consistency
    if (b.written < N - 1) {
        b.buf[b.written++] = ' ';
        b.buf[b.written] = '\0';
    }
    return b;
}
template<size_t N>
inline ::std::ostream& operator<<(::std::ostream& os, const TBuffer<N>& TBuffer) 
{
    os << TBuffer.buf; 
    return os;
}

// Compare TBuffer to string_view (covers string literals AND ::std::string seamlessly)
template<size_t N>
inline bool operator==(const ETCS::TBuffer<N>& lhs, ::std::string_view rhs) { 
    return rhs == ::std::string_view(lhs.buf, lhs.written); 
}
template<size_t N>
inline bool operator!=(const ETCS::TBuffer<N>& lhs, ::std::string_view rhs) { return !(lhs == rhs); }

// Reverse
template<size_t N>
inline bool operator==(::std::string_view lhs, const ETCS::TBuffer<N>& rhs) { return rhs == lhs; }
template<size_t N>
inline bool operator!=(::std::string_view lhs, const ETCS::TBuffer<N>& rhs) { return !(lhs == rhs); }

} // namespace ETCS

// for unordered map compatibility
namespace std 
{
    template <size_t N>
    struct hash<ETCS::TBuffer<N>> 
    {
        // Use string_view to hash the actual content safely
        ::std::size_t operator()(const ETCS::TBuffer<N>& b) const {
            return ::std::hash<::std::string_view>{}(::std::string_view(b.buf, b.written));
        }
    };
}

#endif
