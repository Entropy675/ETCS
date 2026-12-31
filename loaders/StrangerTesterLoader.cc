// StrangerTesterLoader.cc
//
// HttpsOrigin and DnsResolver (modules/NetworkProvider) against a web server and
// a name server of this tester's own, on this machine: a few lines of Python
// each. Then Namecheap (modules/DDNSProvider) over the two of them. Nothing
// leaves the machine.
//
// Needs NetworkProvider.so, DDNSProvider.so and ShellProvider.so beside the
// binary, and python3 and openssl on the path.

#include "../ETCS.h"
#include "../core/CommandExecutor.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace
{
int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& what)
{
    std::printf("[%s]  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}

// A tester's wait for another process or thread: it gives up, and the case fails.
bool comes(const std::function<bool()>& is, int seconds = 10)
{
    for (int i = 0; i < seconds * 200 && !is(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return is();
}

// Answers by its path. /echo gives the request back as it came. /getip says what
// the file `ip` does, and /update changes the file `records`, for the password
// "right horse" and a name that is in it.
const char* kWeb = R"PY(
import os, socket, ssl, sys, threading, urllib.parse
cert, key, log = sys.argv[1:4]
home = os.path.dirname(cert)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
s = socket.socket()
s.bind(('127.0.0.1', 0))
s.listen(16)
print(s.getsockname()[1], flush=True)
lock = threading.Lock()
def note(line):
    with lock:
        with open(log, 'a') as f:
            f.write(line + '\n')
def serve(c):
    note('CONNECT')
    goodbye = True
    try:
        c = ctx.wrap_socket(c, server_side=True)
        f = c.makefile('rb')
        head = b''
        while not head.endswith(b'\r\n\r\n'):
            line = f.readline()
            if not line:
                return
            head += line
        body = b''
        for h in head.split(b'\r\n'):
            if h.lower().startswith(b'content-length:'):
                body = f.read(int(h.split(b':')[1]))
        path = head.split(b' ')[1].decode()
        note('ASKED ' + path)
        def sized(b, status='200 OK', more=''):
            c.sendall(('HTTP/1.1 %s\r\n%sContent-Length: %d\r\n\r\n' % (status, more, len(b))).encode() + b)
        if path.startswith('/echo'):
            sized(head + body)
        elif path == '/getip':
            says = open(home + '/ip').read()
            if says == 'mute':
                f.read(1)
                return
            sized(says.encode(), '500 No' if says == 'broken' else '200 OK')
        elif path.startswith('/update?'):
            want = dict(urllib.parse.parse_qsl(path[8:]))
            name = (want['host'] + '.' if want['host'] != '@' else '') + want['domain']
            lines = open(home + '/records').read().splitlines()
            bad = 'Passwords do not match' if want['password'] != 'right horse' else \
                  'No Records updated. A record not Found;' if not any(l.startswith(name + ' A ') for l in lines) else ''
            note('UPDATE %s %s' % (name, want['ip']))
            if not bad:
                with open(home + '/records', 'w') as r:
                    r.write(''.join(l + '\n' for l in lines if not l.startswith(name + ' A ')) + name + ' A ' + want['ip'] + '\n')
            sized(('<?xml version="1.0"?><interface-response><ErrCount>%d</ErrCount>%s<Done>true</Done></interface-response>'
                   % (bool(bad), '<errors><Err1>%s</Err1></errors>' % bad if bad else '')).encode())
        elif path == '/chunks':
            c.sendall(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\none \r\n')
            c.sendall(b'3;x=y\r\ntwo\r\n0\r\nTrailer: t\r\n\r\n')
        elif path == '/chunks-cut':
            c.sendall(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\none \r\n')
        elif path == '/chunks-bad':
            c.sendall(b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\none \r\n')
        elif path == '/length-cut':
            c.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort')
        elif path == '/lengths':
            c.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 5\r\n\r\nshort')
        elif path == '/open':
            c.sendall(b'HTTP/1.1 200 OK\r\n\r\nto the end')
        elif path == '/open-cut':
            c.sendall(b'HTTP/1.1 200 OK\r\n\r\nto the e')
            goodbye = False
        elif path == '/wait':
            c.sendall(b'HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: x\r\n\r\n')
            sized(b'after')
        elif path == '/moved':
            sized(b'', '302 Found', 'Location: https://elsewhere.example/\r\n')
        elif path == '/none':
            c.sendall(b'HTTP/1.1 204 No Content\r\n\r\n')
        elif path == '/head':
            c.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n')
        elif path == '/fits':
            sized(b'f' * (65536 - 5))
        elif path == '/big':
            sized(b'b' * (65536 - 4))
        elif path == '/big-open':
            c.sendall(b'HTTP/1.1 200 OK\r\n\r\n' + b'b' * 70000)
        elif path == '/zipped':
            sized(b'x', more='Transfer-Encoding: gzip\r\n')
        elif path == '/nul':
            sized(b'a\0b')
        elif path == '/other':
            c.sendall(b'220 a mail server\r\n\r\n')
        elif path == '/mute':
            while f.read(1):
                pass
        else:
            sized(b'what', '404 Not Found')
        if goodbye:
            c = c.unwrap()
    except Exception as e:
        note('ERROR ' + type(e).__name__)
    finally:
        try:
            c.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        c.close()
while True:
    c, _ = s.accept()
    threading.Thread(target=serve, args=(c,), daemon=True).start()
)PY";

// Answers by the name's first label. /records holds what the other names have:
// "name type value" a line, read at each question.
const char* kNames = R"PY(
import socket, struct, sys, threading
records, log = sys.argv[1:3]
s = socket.socket()
s.bind(('127.0.0.1', 0))
s.listen(16)
print(s.getsockname()[1], flush=True)
def name(n):
    return b''.join(bytes([len(p)]) + p.encode() for p in n.split('.')) + b'\0'
def rr(kind, data, owner=b'\xc0\x0c'):
    return owner + struct.pack('>HHIH', kind, 1, 60, len(data)) + data
def serve(c):
    f = c.makefile('rb')
    q = f.read(struct.unpack('>H', f.read(2))[0])
    at, labels = 12, []
    while q[at]:
        labels.append(q[at + 1:at + 1 + q[at]].decode())
        at += 1 + q[at]
    kind = struct.unpack('>H', q[at + 1:at + 3])[0]
    asked = '.'.join(labels)
    with open(log, 'a') as l:
        l.write('ASKED %s %d\n' % (asked, kind))
    ident, question = q[:2], q[12:at + 5]
    flags, rrs, more = 0x8400, [], b''             # an answer, from the name's own server
    a = lambda ip: rr(1, socket.inet_aton(ip))
    first = labels[0]
    if first == 'gone':       flags |= 3
    elif first == 'fail':     flags |= 2
    elif first == 'refused':  flags |= 5; question = b''
    elif first == 'elsewhere': flags = 0x8000      # go and ask those
    elif first == 'lookedup': flags = 0x8180       # looked up for us: there is none
    elif first == 'alias':    rrs = [rr(5, name('web.example.org')), rr(1, socket.inet_aton('10.0.0.9'), name('web.example.org'))]
    elif first == 'aliasonly': rrs = [rr(5, name('web.example.org'))]
    elif first == 'otherid':  ident = bytes([ident[0] ^ 1, ident[1]]); rrs = [a('10.0.0.1')]
    elif first == 'othername': question = name('x.example.org') + question[-4:]; rrs = [a('10.0.0.1')]
    elif first == 'cut':      rrs = [a('10.0.0.1')[:-2]]
    elif first == 'longname': rrs = [b'\x3fabc']
    elif first == 'badsize':  rrs = [rr(1, b'\x0a\0\0')]
    elif first == 'mute':
        while f.read(1):
            pass
        return
    else:
        for line in open(records):
            n, t, v = line.split()
            if n == asked.lower() and t == ('A' if kind == 1 else 'AAAA'):
                rrs.append(rr(kind, socket.inet_pton(socket.AF_INET if kind == 1 else socket.AF_INET6, v)))
    m = ident + struct.pack('>HHHHH', flags, 1 if question else 0, len(rrs), 0, 0) + question + b''.join(rrs)
    m = struct.pack('>H', len(m)) + m
    if first == 'short':
        m = m[:-3]
    c.sendall(m[:5])
    c.sendall(m[5:])
    c.close()
while True:
    c, _ = s.accept()
    threading.Thread(target=serve, args=(c,), daemon=True).start()
)PY";

std::string dir;

// A stand-in of Python's, on a port of its own.
struct StandIn
{
    FILE*       pipe = nullptr;
    int         port = 0;
    std::string log;

    StandIn(const std::string& script, const std::string& args)
    {
        static int n = 0;
        log = dir + "/standin" + std::to_string(++n) + ".log";
        // exec, so that the shell's process is the stand-in's and kill() is its end.
        const std::string cmd = "echo $$; exec python3 -u " + dir + "/" + script + " " + args + " " + log;
        pipe = ::popen(cmd.c_str(), "r");
        int pid = 0;
        if (pipe && std::fscanf(pipe, "%d", &pid) == 1 && std::fscanf(pipe, "%d", &port) == 1) pid_ = pid;
    }
    ~StandIn() { if (pid_) ::kill(pid_, SIGKILL); if (pipe) ::pclose(pipe); }
    size_t count(const std::string& start) const
    {
        std::ifstream f(log);
        size_t n = 0;
        for (std::string l; std::getline(f, l); ) n += l.compare(0, start.size(), start) == 0;
        return n;
    }
private:
    int pid_ = 0;
};
struct Web : StandIn
{
    Web() : StandIn("web.py", dir + "/web.pem " + dir + "/web.key") {}
    std::string url(const char* host = "localhost") const { return std::string("https://") + host + ":" + std::to_string(port); }
};

struct Names : StandIn
{
    Names() : StandIn("names.py", dir + "/records") {}
    std::string url() const { return "dns://127.0.0.1:" + std::to_string(port); }
    static void hold(const std::string& lines) { std::ofstream(dir + "/records") << lines; }
};

struct Bench
{
    ETCS::ExecutionContext& env;
    ETCS::ExecSource&       src;
    ETCS::SignalContext&    ctx;

    ETCS::Entity* spawn(const char* m, const char* t) { return ETCS::spawn_entity(m, t, env, src); }
    std::string call(ETCS::Entity* e, const std::string& verb, const std::string& arg = "")
    {
        ETCS::Buffer b;
        b.writeRaw(arg.data(), arg.size());
        e->call(ETCS::Buffer((e->getSourceTag().toString() + "." + verb).c_str()), b, ctx);
        std::string s = b.toString();
        while (!s.empty() && (s.back() == ' ' || s.back() == '\n')) s.pop_back();
        return s;
    }
    bool yes(ETCS::Entity* e, const std::string& verb, const std::string& arg = "") { return call(e, verb, arg) == "1"; }
    static std::string at(ETCS::Entity* e) { return std::to_string(e->getRID()); }
    // A Private that holds `s`, as if it had been typed.
    ETCS::Entity* secret(const std::string& s)
    {
        ETCS::Entity* e = spawn("ShellProvider", "SecretPrompt");
        ETCS::Buffer b;
        b.writeRaw(s.data(), s.size());
        static_cast<Private_*>(e->getInterfacePointer("Private"))->Receive(b);
        return e;
    }
    ETCS::Entity* origin(const std::string& url, bool trust = true)
    {
        ETCS::Entity* o = spawn("NetworkProvider", "HttpsOrigin");
        if (trust) call(o, "Trust", dir + "/web.pem");
        return yes(o, "Open", url) ? o : nullptr;
    }
    // One question put to a stranger (Foreign).
    struct Said { bool answered = false; std::string text; };
    Said ask(ETCS::Entity* e, const std::string& q, ETCS::SignalContext* sc = nullptr)
    {
        std::unique_ptr<ETCS::NBuffer> in(new ETCS::NBuffer()), out(new ETCS::NBuffer());
        in->writeRaw(q.data(), q.size());
        out->writeString("left from before");
        auto* f = static_cast<Foreign_*>(e->getInterfacePointer("Foreign"));
        Said s;
        s.answered = f && f->Exchange(*in, *out, sc ? *sc : ctx);
        s.text     = out->toString();
        return s;
    }
    bool refused(ETCS::Entity* e, const std::string& q) { const Said s = ask(e, q); return !s.answered && s.text.empty(); }
};

bool has(const std::string& in, const std::string& what) { return in.find(what) != std::string::npos; }

void https(Bench& b)
{
    Web web;
    ETCS::Entity* o = b.origin(web.url());
    check(o != nullptr, "HttpsOrigin: opens with an origin");
    if (!o) return;
    const std::string host = "Host: localhost:" + std::to_string(web.port) + "\r\n";

    // 1. What is asked.
    Bench::Said s = b.ask(o, "GET /echo?a=1");
    check(s.answered && s.text.find("200 GET /echo?a=1 HTTP/1.1\r\n" + host) == 0 && !has(s.text, "Content-Length"),
          "HttpsOrigin: a GET is asked as written, with no body, and answered with its status first");
    s = b.ask(o, "POST /echo\na=1&b=2");
    check(s.answered && has(s.text, "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 7\r\n\r\na=1&b=2"),
          "HttpsOrigin: what is behind the first line is the body");
    check(b.yes(o, "Header", "Content-Type 'application/json'") && b.yes(o, "Header", "X-Version '2, or 3'"), "HttpsOrigin: headers are set");
    s = b.ask(o, "PUT /echo\n{}");
    check(has(s.text, "Content-Type: application/json\r\n") && !has(s.text, "urlencoded") && has(s.text, "X-Version: 2, or 3\r\n"),
          "HttpsOrigin: and sent, a type of its own in place of the form's");

    // 2. Secrets.
    ETCS::Entity* key = b.secret("a&b=c d/%");
    check(b.yes(o, "Secret", "key " + Bench::at(key)) && b.yes(o, "Header", "Authorization 'Bearer {secret:key}'"), "HttpsOrigin: a secret is wired");
    s = b.ask(o, "POST /echo?k={secret:key}&z=1\nk={secret:key}");
    check(has(s.text, "POST /echo?k=a%26b%3Dc%20d%2F%25&z=1 HTTP/1.1"), "HttpsOrigin: percent-encoded in a path");
    check(has(s.text, "Authorization: Bearer a&b=c d/%\r\n") && has(s.text, "Content-Length: 11\r\n\r\nk=a&b=c d/%"),
          "HttpsOrigin: and as it is in a header and in a body");
    ETCS::Buffer other;
    other.writeString("second");
    static_cast<Ephemeral_*>(key->getInterfacePointer("Ephemeral"))->Reset();
    const size_t before = web.count("CONNECT");
    check(b.refused(o, "GET /echo") && web.count("CONNECT") == before, "HttpsOrigin: with nothing held, the question stops before the dial");
    static_cast<Private_*>(key->getInterfacePointer("Private"))->Receive(other);
    check(has(b.ask(o, "GET /echo").text, "Bearer second\r\n"), "HttpsOrigin: each request asks the Private again");
    ETCS::Entity* o2 = b.origin(web.url());
    check(b.refused(o2, "GET /echo?{secret:key}"), "HttpsOrigin: a secret wired to one is not another's");
    b.call(o2, "Secret", "line " + Bench::at(b.secret("x\r\nEvil: y")));
    check(b.yes(o2, "Header", "X-Key {secret:line}") && b.refused(o2, "GET /echo"), "HttpsOrigin: a secret that would end a header is refused");

    // 3. What comes back.
    ETCS::Entity* a = b.origin(web.url());
    check(b.ask(a, "GET /chunks").text == "200 one two", "HttpsOrigin: an answer in chunks is put together");
    check(b.ask(a, "GET /open").text == "200 to the end", "HttpsOrigin: one with no length ends with the connection");
    check(b.ask(a, "GET /wait").text == "200 after", "HttpsOrigin: what only says to wait is passed over");
    check(b.ask(a, "GET /moved").text == "302 ", "HttpsOrigin: a redirect is the answer, and is not followed");
    check(b.ask(a, "GET /none").text == "204 " && b.ask(a, "HEAD /head").text == "200 ", "HttpsOrigin: an answer without a body is not waited on for one");
    check(b.ask(a, "GET /nowhere").text == "404 what", "HttpsOrigin: a refusal by the service is an answer");
    check(b.ask(a, "GET /nul").text == std::string("200 a\0b", 7), "HttpsOrigin: every byte of it, zeros too");
    check(b.refused(a, "GET /length-cut"), "HttpsOrigin: cut short of its length, it is no answer");
    check(b.refused(a, "GET /chunks-cut"), "HttpsOrigin: cut between chunks, it is no answer");
    check(b.refused(a, "GET /open-cut"), "HttpsOrigin: with no length and no goodbye under TLS, it is no answer");
    check(b.refused(a, "GET /chunks-bad") && b.refused(a, "GET /lengths") && b.refused(a, "GET /zipped") && b.refused(a, "GET /other"),
          "HttpsOrigin: bad chunks, two lengths, another coding and another protocol are none either");
    check(b.ask(a, "GET /fits").text.size() == 65535, "HttpsOrigin: an answer that just fits is whole");
    check(b.refused(a, "GET /big") && b.refused(a, "GET /big-open"), "HttpsOrigin: one a Buffer does not hold is refused, not cut");

    // 4. Who is asked, and how.
    const size_t asked = web.count("CONNECT");
    check(b.refused(a, "GET https://elsewhere.example/") && b.refused(a, "GET /a b") && b.refused(a, "GET /a\r\nX: y")
          && b.refused(a, "get /a") && b.refused(a, "/a") && b.refused(a, "") && web.count("CONNECT") == asked,
          "HttpsOrigin: a question names a method and a path, and nothing else gets out");
    check(!b.yes(a, "Open", "https://elsewhere.example") && b.yes(a, "Open", web.url() + "/"), "HttpsOrigin: it opens again only as the origin it is");
    ETCS::Entity* bad = b.spawn("NetworkProvider", "HttpsOrigin");
    check(!b.yes(bad, "Open", "http://localhost") && !b.yes(bad, "Open", "https://") && !b.yes(bad, "Open", "https://a/b")
          && !b.yes(bad, "Open", "https://u@a"), "HttpsOrigin: http, a path or a user in it do not open");
    check(!b.yes(bad, "Header", "Host x") && !b.yes(bad, "Header", "'A B' x") && !b.yes(bad, "Header", "A 'x\r\nB: y'"),
          "HttpsOrigin: nor does a header that is this end's, or that would end its line");
    check(b.refused(b.origin(web.url(), false), "GET /echo") && b.refused(b.origin(web.url("127.0.0.1")), "GET /echo")
          && web.count("ASKED") == web.count("CONNECT") - 2, "HttpsOrigin: a certificate nothing vouches for, or for another name: nothing is asked");
    check(b.yes(a, "Close") && b.refused(a, "GET /echo") && b.yes(a, "Open", web.url()) && b.ask(a, "GET /echo").answered,
          "HttpsOrigin: closed, it asks nothing; opened again, it does");

    // 5. No clock: it waits until something ends it.
    {
        ETCS::SignalFlag    stop{ 0 };
        ETCS::SignalContext sc;
        sc.setParent(&b.ctx); sc.interrupt = &stop;
        std::atomic<int> done{ 0 };
        std::thread t([&] { done = b.ask(a, "GET /mute", &sc).answered ? 2 : 1; });
        check(comes([&] { return web.count("ASKED /mute") == 1; }), "HttpsOrigin: it waits for a service that says nothing");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(done == 0, "HttpsOrigin: for as long as it takes");
        stop.store(1);
        ETCS::Cross();
        check(comes([&] { return done != 0; }) && done == 1, "HttpsOrigin: until a signal ends it");
        t.join();
    }
    {
        std::atomic<int> done{ 0 };
        std::thread t([&] { done = b.ask(a, "GET /mute").answered ? 2 : 1; });
        comes([&] { return web.count("ASKED /mute") == 2; });
        b.call(a, "Delete");
        check(comes([&] { return done != 0; }) && done == 1, "HttpsOrigin: or until it is deleted");
        t.join();
    }
}

void dns(Bench& b)
{
    Names::hold("example.org A 10.0.0.2\nexample.org A 10.0.0.1\nexample.org AAAA 2001:db8::1\nshort.example.org A 10.0.0.1\n");
    Names names;
    ETCS::Entity* n = b.spawn("NetworkProvider", "DnsResolver");
    check(b.yes(n, "Open", names.url()), "DnsResolver: opens with a name server");
    check(!b.yes(b.spawn("NetworkProvider", "DnsResolver"), "Open", "127.0.0.1") && !b.yes(b.spawn("NetworkProvider", "DnsResolver"), "Open", "dns://"),
          "DnsResolver: and with nothing else");
    Bench::Said s = b.ask(n, "example.org");
    check(s.answered && s.text == "10.0.0.1 10.0.0.2", "DnsResolver: a name's addresses, all of them, sorted");
    check(b.ask(n, "EXAMPLE.org. AAAA").text == "2001:db8::1", "DnsResolver: and those of IPv6");
    check(b.ask(n, "alias.example.org").text == "10.0.0.9", "DnsResolver: an alias is what it stands for");
    const auto none = [&](const char* q) { const Bench::Said a = b.ask(n, q); return a.answered && a.text.empty(); };
    check(none("gone.example.org") && none("bare.example.org") && none("lookedup.example.org"),
          "DnsResolver: a name that is not there, or has no address, is answered with none");
    check(b.refused(n, "fail.example.org") && b.refused(n, "refused.example.org"), "DnsResolver: a server that fails or refuses has not said there is none");
    check(b.refused(n, "elsewhere.example.org") && b.refused(n, "aliasonly.example.org"), "DnsResolver: nor has one that points at another server or name");
    check(b.refused(n, "otherid.example.org") && b.refused(n, "othername.example.org"), "DnsResolver: an answer to another question is none");
    check(b.refused(n, "cut.example.org") && b.refused(n, "longname.example.org") && b.refused(n, "badsize.example.org") && b.refused(n, "short.example.org"),
          "DnsResolver: nor is one that ends too soon, inside or on the wire");
    const size_t asked = names.count("ASKED");
    check(b.refused(n, "") && b.refused(n, "a..b") && b.refused(n, "a b") && b.refused(n, "a.org MX") && b.refused(n, "a/b.org")
          && b.refused(n, std::string(64, 'a') + ".org") && names.count("ASKED") == asked, "DnsResolver: what is no name is not asked");
    check(b.yes(n, "Close") && b.refused(n, "example.org") && b.yes(n, "Open", names.url()), "DnsResolver: closed, it asks nothing");
    {
        ETCS::Entity* down = b.spawn("NetworkProvider", "DnsResolver");
        { Names gone; b.call(down, "Open", gone.url()); }
        check(b.refused(down, "example.org"), "DnsResolver: a server that is not there has said nothing");
    }
    ETCS::SignalFlag    stop{ 0 };
    ETCS::SignalContext sc;
    sc.setParent(&b.ctx); sc.interrupt = &stop;
    std::atomic<int> done{ 0 };
    std::thread t([&] { done = b.ask(n, "mute.example.org", &sc).answered ? 2 : 1; });
    comes([&] { return names.count("ASKED mute") == 1; });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    check(done == 0, "DnsResolver: it waits for a server that says nothing");
    stop.store(1);
    ETCS::Cross();
    check(comes([&] { return done != 0; }) && done == 1, "DnsResolver: until a signal ends it");
    t.join();
}

void ddns(Bench& b)
{
    Web web;
    std::unique_ptr<Names> names(new Names());
    const auto ip = [](const char* says) { std::ofstream(dir + "/ip") << says; };
    ETCS::Entity* right = b.secret("right horse");
    ETCS::Entity* service = b.origin(web.url());
    ETCS::Entity* server  = b.spawn("NetworkProvider", "DnsResolver");
    b.call(service, "Secret", "password " + Bench::at(right));
    b.call(server, "Open", names->url());
    const std::string both = " " + Bench::at(service) + " " + Bench::at(server);
    const auto record = [&](const std::string& what, const std::string& on)
    {
        ETCS::Entity* r = b.spawn("DDNSProvider", "Namecheap");
        return b.yes(r, "Open", what + on) ? r : nullptr;
    };
    ip("10.0.0.7\n");
    Names::hold("example.org A 10.0.0.1\nwww.example.org A 10.0.0.7\ntwo.example.org A 10.0.0.1\ntwo.example.org A 10.0.0.7\n");

    ETCS::Entity* www = record("www example.org", both);
    ETCS::Entity* apex = record("@ example.org", both);
    check(www && apex, "Namecheap: opens with a host, a domain and its two strangers");
    if (!www || !apex) return;
    check(!record("www example.org", " " + Bench::at(server) + " " + Bench::at(service)) && !record("www example.org", " 0 0")
          && !record("www example.org", " " + Bench::at(right) + " " + Bench::at(server)), "Namecheap: and not with others, or the two the wrong way round");
    check(!record("a&b example.org", both) && !record("www ''", both), "Namecheap: nor with what is no name");

    check(b.yes(www, "Update") && web.count("UPDATE") == 0, "Namecheap: a record that has our address is left alone");
    check(b.yes(apex, "Update") && web.count("UPDATE example.org 10.0.0.7") == 1 && b.ask(server, "example.org").text == "10.0.0.7",
          "Namecheap: one that has another gets ours, `@` being the domain itself");
    check(b.yes(apex, "Update") && web.count("UPDATE") == 1, "Namecheap: once");
    check(b.yes(record("two example.org", both), "Update") && web.count("UPDATE") == 1, "Namecheap: ours beside another is not out of date");

    ip("10.0.0.8");
    check(!b.yes(record("fail example.org", both), "Update") && !b.yes(record("elsewhere example.org", both), "Update") && web.count("UPDATE") == 1,
          "Namecheap: when the name server will not say, nothing is sent");
    check(!b.yes(record("bare example.org", both), "Update") && web.count("UPDATE bare.example.org") == 1,
          "Namecheap: a record that is not there is sent, and what the service refuses is a failure");
    ip("broken");
    const bool broken = b.yes(apex, "Update");
    ip("<html>sign in</html>");
    check(!broken && !b.yes(apex, "Update") && web.count("UPDATE") == 2, "Namecheap: when our address is not known, nothing is sent");

    ip("10.0.0.9");
    static_cast<Ephemeral_*>(right->getInterfacePointer("Ephemeral"))->Reset();
    check(!b.yes(apex, "Update") && web.count("UPDATE") == 2, "Namecheap: with no password held, nothing is sent");
    ETCS::Buffer wrong;
    wrong.writeString("wrong horse");
    static_cast<Private_*>(right->getInterfacePointer("Private"))->Receive(wrong);
    check(!b.yes(apex, "Update") && web.count("UPDATE example.org 10.0.0.9") == 1 && b.ask(server, "example.org").text == "10.0.0.7",
          "Namecheap: a wrong password is a failure, and the record stays");

    names.reset();
    check(!b.yes(apex, "Update") && web.count("UPDATE") == 3, "Namecheap: with the name server gone, nothing is sent");
    check(b.yes(apex, "Close") && !b.yes(apex, "Update"), "Namecheap: closed, it does nothing");

    // Deleted while it waits, and its stranger deleted while it waits on that.
    ip("mute");
    for (ETCS::Entity* gone : { www, service })
    {
        ETCS::Entity* r = gone == www ? www : record("www example.org", both);
        const size_t before = web.count("ASKED /getip");
        std::atomic<int> done{ 0 };
        std::thread t([&] { done = b.yes(r, "Update") ? 2 : 1; });
        comes([&] { return web.count("ASKED /getip") == before + 1; });
        b.call(gone, "Delete");
        check(comes([&] { return done != 0; }) && done == 1,
              gone == www ? "Namecheap: a Delete ends an Update that waits" : "Namecheap: and so does one of the stranger it waits on");
        t.join();
    }
}
}

int main()
{
    char tmp[] = "/tmp/etcs_stranger_XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    dir = tmp;
    std::ofstream(dir + "/web.py") << kWeb;
    std::ofstream(dir + "/names.py") << kNames;
    const std::string cert = "openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=localhost "
                             "-addext subjectAltName=DNS:localhost -keyout " + dir + "/web.key -out " + dir + "/web.pem 2>/dev/null";
    if (std::system(cert.c_str()) != 0) { std::printf("[FAIL]  openssl made no certificate\n"); return 1; }
    {
        WIRE_CONTEXT();
        Bench b{ env, loader, ctx };
        if (!b.spawn("NetworkProvider", "HttpsOrigin") || !b.spawn("DDNSProvider", "Namecheap")) { std::printf("[FAIL]  a module did not load\n"); return 1; }
        https(b);
        dns(b);
        ddns(b);
    }
    ETCS::PendingUnloadRegistry::getInstance().join_all();   // wait out the modules' unload-recheck threads
    std::filesystem::remove_all(dir);
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
