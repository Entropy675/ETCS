#ifndef ETCS_LOADERS_WEBSTART_H__
#define ETCS_LOADERS_WEBSTART_H__
#if defined(__EMSCRIPTEN__)
#include <atomic>
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

EM_JS_DEPS(web_start, "$stringToNewUTF8");

/*
 * WebStart -- brings what a start script needs into the browser, before main's
 * work begins.
 *
 *     WebStart::With("boot.etcs", []{ ... });
 *
 * THE PAGE NAMES ONE SCRIPT AND NOTHING ELSE. A script states what it runs and
 * detaches, and every type it spawns by module, so reading it says which files
 * come next. Each is fetched once, written where the runtime opens it, and
 * read the same way, until nothing is waited for. What is in the script is what
 * the page costs: a page that names no module but the Shell's fetches no other.
 *
 * A SCRIPT is fetched by the name it is called by, relative to the script that
 * calls it (the first one's to the page), and kept under that name: the file a
 * `run` line opens is the file its line asked for (resolve_script_path). A MODULE is fetched from where the loader itself came from, so the
 * loader and its modules are always one build's.
 *
 * ON THE PAGE'S OWN THREAD, WITHOUT WAITING ON IT. Every fetch is a request
 * with an answer, and the last answer calls the continuation. The modules have
 * to be here first because they are opened before any other thread exists
 * (preload_web_modules).
 *
 * A SCRIPT ASKED FOR AT THE PROMPT comes the same way (bring): it is fetched
 * from beside the page when its name is typed. Its modules have to be here
 * already, for the reason above; one that isn't is named by the refusal.
 *
 * A file that doesn't come is said and passed over. The script that needs it
 * then refuses to start and names it (report_preflight), as it does on a disk.
 */
class WebStart
{
public:
    static void With(const std::string& script, std::function<void()> then)
    {
        WebStart& w = it();
        w.then_.push_back(std::move(then));
        w.wanted_ = 1;                          // held until everything asked for here is asked for
        w.module("ShellProvider");              // the session's terminal, whatever the script says
        if (!script.empty()) w.script(script);
        w.settle();
        ETCS::web_bring_script = &bring;
    }

private:
    struct Ask { std::string name; bool is_script; };

    // Asleep on the crossing word until the answer is there or a signal is
    // raised. The page's own thread can't wait. A fetch that was left under way
    // still finishes, and the next one asked for ends with it.
    static void bring(const std::string& script)
    {
        if (emscripten_is_main_runtime_thread()) return;
        struct Asked { std::string script; std::shared_ptr<std::atomic<bool>> here; };
        const auto here = std::make_shared<std::atomic<bool>>(false);
        emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(), [](void* arg)
        {
            std::unique_ptr<Asked> asked(static_cast<Asked*>(arg));
            WebStart& w = it();
            w.then_.push_back([here = asked->here] { here->store(true, std::memory_order_release); ETCS::Cross(); });
            ++w.wanted_;
            w.script(asked->script);
            w.settle();
        }, new Asked{script, here});
        const ETCS::SignalContext& root = ETCS::RootSignalContext();
        for (;;)
        {
            const uint32_t seen = ETCS::Crossings().load(std::memory_order_acquire);
            if (here->load(std::memory_order_acquire) || root.isInterrupted() || root.isTerminated()) return;
            ETCS::WaitCrossing(seen);
        }
    }

    static WebStart& it() { static WebStart w; return w; }

    void script(const std::string& path)
    {
        if (seen_.insert(path).second) fetch(path.c_str(), new Ask{path, true});
    }
    void module(const std::string& name)
    {
        if (!seen_.insert(name + ".wasm").second) return;
        char* url = static_cast<char*>(EM_ASM_PTR({
            return stringToNewUTF8(locateFile(UTF8ToString($0) + '.wasm'));
        }, name.c_str()));
        fetch(url, new Ask{name + ".wasm", false});
        std::free(url);
    }

    void fetch(const char* url, Ask* ask)
    {
        ++wanted_;
        ++asked_;
        emscripten_async_wget_data(url, ask,
            [](void* arg, void* bytes, int size) { it().came(static_cast<Ask*>(arg), static_cast<const char*>(bytes), size); },
            [](void* arg)                        { it().missing(static_cast<Ask*>(arg)); });
    }

    void came(Ask* ask, const char* bytes, int size)
    {
        const std::filesystem::path at(ask->name);
        std::error_code ec;
        if (at.has_parent_path()) std::filesystem::create_directories(at.parent_path(), ec);
        std::ofstream(at, std::ios::binary).write(bytes, size);
        if (ask->is_script) read(std::string(bytes, static_cast<size_t>(size)), at.parent_path());
        delete ask;
        settle();
    }
    void missing(Ask* ask)
    {
        std::cerr << COLOR_WARN << "etcs: " << ask->name << " did not come from the server." << COLOR_RESET << "\n";
        delete ask;
        settle();
    }

    // What a script needs beside itself: the scripts it starts, the modules it
    // takes types from.
    void read(const std::string& text, const std::filesystem::path& from)
    {
        std::istringstream in(text);
        std::vector<ETCS::ScriptLine> lines;
        ETCS::read_script(in, lines);
        for (const auto& line : lines)
        {
            if (const auto* d = std::get_if<ETCS::CmdDetach>(&line.cmd))       script((from / d->script).string());
            if (const auto* r = std::get_if<ETCS::CmdRun>(&line.cmd))          script((from / r->script).string());
            if (const auto* a = std::get_if<ETCS::CmdAcquire>(&line.cmd))      module(a->module);
            if (const auto* c = std::get_if<ETCS::CmdChildAcquire>(&line.cmd)) module(c->module);
        }
    }

    void settle()
    {
        const int here = asked_ - (--wanted_);
        say(here, asked_);
        if (wanted_ != 0) return;
        std::vector<std::function<void()>> then;
        then.swap(then_);
        for (auto& f : then) f();
        say(0, 0);
    }
    static void say(int here, int asked)
    {
        EM_ASM({ if (Module['setStatus']) Module['setStatus']($1 ? "loading " + $0 + " of " + $1 : ""); }, here, asked);
    }

    std::vector<std::function<void()>> then_;     // the page's thread only, like the rest
    std::unordered_set<std::string>    seen_;
    int                                wanted_ = 0;
    int                                asked_  = 0;
};

#endif // __EMSCRIPTEN__
#endif // ETCS_LOADERS_WEBSTART_H__
