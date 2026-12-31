// MailRelayTesterLoader.cc
//
// MailRelay (modules/NetworkProvider) against a mail server of this tester's
// own, on this machine: a few lines of Python that speak SMTP over TLS and
// write down what they were told. No mail leaves the machine.
//
// Needs NetworkProvider.so, AccountProvider.so, DatabaseProvider.so and
// ShellProvider.so beside the binary, and python3 and openssl on the path.

#include "../ETCS.h"
#include "../core/CommandExecutor.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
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

// What it does is its first argument:
//   tls       TLS from the first byte
//   starttls  plain, then STARTTLS
//   inject    starttls, with a line pushed in behind the 220
//   login     tls, offering AUTH LOGIN only
//   mute      takes the connection and says nothing
//   noplain   plain, and offers no STARTTLS
// The password it takes is "right horse"; a recipient starting "nobody" is
// refused.
const char* kRelay = R"PY(
import base64, socket, ssl, sys, threading
mode, cert, key, log = sys.argv[1:5]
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
    try:
        if mode == 'mute':
            while c.recv(100):
                pass
            return
        if mode in ('tls', 'login'):
            c = ctx.wrap_socket(c, server_side=True)
        f = c.makefile('rb')
        def say(t):
            c.sendall((t + '\r\n').encode())
        say('220 ready')
        while True:
            raw = f.readline()
            if not raw:
                return
            line = raw.decode().rstrip('\r\n')
            word = line.split(' ')[0].upper()
            if word == 'EHLO':
                offers = []
                if mode in ('starttls', 'inject') and not isinstance(c, ssl.SSLSocket):
                    offers = ['STARTTLS']
                elif isinstance(c, ssl.SSLSocket):
                    offers = ['AUTH LOGIN' if mode == 'login' else 'AUTH PLAIN LOGIN']
                for o in ['relay'] + offers[:-1]:
                    say('250-' + o)
                say('250 ' + (offers[-1] if offers else 'relay'))
            elif word == 'STARTTLS':
                if mode == 'noplain':
                    say('502 no')
                    continue
                c.sendall(b'220 go\r\n' + (b'250 pushed in\r\n' if mode == 'inject' else b''))
                c = ctx.wrap_socket(c, server_side=True)
                f = c.makefile('rb')
            elif line.upper().startswith('AUTH PLAIN '):
                _, user, pw = base64.b64decode(line[11:]).decode().split('\0')
                note('AUTH PLAIN ' + user)
                say('235 in' if pw == 'right horse' else '535 no')
            elif line.upper() == 'AUTH LOGIN':
                say('334 VXNlcm5hbWU6')
                user = base64.b64decode(f.readline()).decode()
                say('334 UGFzc3dvcmQ6')
                pw = base64.b64decode(f.readline()).decode()
                note('AUTH LOGIN ' + user)
                say('235 in' if pw == 'right horse' else '535 no')
            elif word == 'MAIL':
                note(line)
                say('250 ok')
            elif word == 'RCPT':
                note(line)
                say('550 nobody' if '<nobody' in line else '250 ok')
            elif word == 'DATA':
                say('354 go on')
                body = []
                while True:
                    part = f.readline()
                    if not part:
                        return
                    if part == b'.\r\n':
                        break
                    body.append(part)
                note('DATA ' + base64.b64encode(b''.join(body)).decode())
                say('250 taken')
            elif word == 'QUIT':
                say('221 bye')
                return
            else:
                say('500 what')
    except Exception as e:
        note('ERROR ' + type(e).__name__)
    finally:
        try:
            c.close()
        except Exception:
            pass
while True:
    c, _ = s.accept()
    threading.Thread(target=serve, args=(c,), daemon=True).start()
)PY";

std::string dir;

struct Relay
{
    FILE*       pipe = nullptr;
    int         port = 0;
    std::string log;

    explicit Relay(const std::string& mode, const std::string& cert = "relay")
    {
        static int n = 0;
        log = dir + "/relay" + std::to_string(++n) + ".log";
        // exec, so that the shell's process is the relay's and kill() is its end.
        const std::string cmd = "echo $$; exec python3 -u " + dir + "/relay.py " + mode + " " + dir + "/" + cert + ".pem "
                              + dir + "/" + cert + ".key " + log;
        pipe = ::popen(cmd.c_str(), "r");
        int pid = 0;
        if (pipe && std::fscanf(pipe, "%d", &pid) == 1 && std::fscanf(pipe, "%d", &port) == 1) pid_ = pid;
    }
    ~Relay() { if (pid_) ::kill(pid_, SIGKILL); if (pipe) ::pclose(pipe); }

    std::vector<std::string> lines(const std::string& start) const
    {
        std::ifstream f(log);
        std::vector<std::string> out;
        for (std::string l; std::getline(f, l); ) if (l.compare(0, start.size(), start) == 0) out.push_back(l);
        return out;
    }
    size_t count(const std::string& start) const { return lines(start).size(); }
    // The mail of that place in the order they came, as text.
    std::string mail(size_t at) const
    {
        const auto all = lines("DATA ");
        if (at >= all.size()) return {};
        static const std::string a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        uint32_t bits = 0; int n = 0;
        for (size_t i = 5; i < all[at].size(); ++i)
        {
            const size_t v = a.find(all[at][i]);
            if (v == std::string::npos) continue;
            bits = bits << 6 | static_cast<uint32_t>(v); n += 6;
            if (n >= 8) { n -= 8; out += static_cast<char>(bits >> n & 0xff); }
        }
        return out;
    }
private:
    int pid_ = 0;
};

struct Bench
{
    ETCS::ExecutionContext& env;
    ETCS::ExecSource&       src;
    ETCS::SignalContext&    ctx;
    ETCS::Entity *rows = nullptr, *all = nullptr, *desk = nullptr;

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
    // A relay entity pointed at `server`.
    ETCS::Entity* relay(const std::string& url, ETCS::Entity* password, const char* trust = "relay")
    {
        ETCS::Entity* m = spawn("NetworkProvider", "MailRelay");
        call(m, "SetSender", "'no-reply@example.org' Example Accounts");
        if (trust) call(m, "Trust", dir + "/" + trust + ".pem");
        const bool open = yes(m, "Open", url + (password ? " 'mailer@example.org' " + at(password) : std::string()));
        return open ? m : nullptr;
    }
    static std::string url(const char* scheme, const Relay& r, const char* host = "localhost")
    { return std::string(scheme) + "://" + host + ":" + std::to_string(r.port); }

    // One mail put to the relay as a question of its own (Foreign).
    bool exchange(ETCS::Entity* m, const std::string& q, std::string* answer = nullptr, ETCS::SignalContext* sc = nullptr)
    {
        std::unique_ptr<ETCS::NBuffer> in(new ETCS::NBuffer()), out(new ETCS::NBuffer());
        in->writeString(q.c_str());
        auto* f = static_cast<Foreign_*>(m->getInterfacePointer("Foreign"));
        const bool ok = f && f->Exchange(*in, *out, sc ? *sc : ctx);
        if (answer) *answer = out->toString();
        return ok;
    }
    static std::string note(const std::string& to, const std::string& body) { return to + "\nA note\n0\n" + body; }
    std::string letters(const char* sql) { return call(rows, "Query", sql); }
};

// The stream `accounts.Letters() -> mail.Post()`, on a thread of its own.
struct Stream
{
    ETCS::SignalFlag    stop{ 0 };
    ETCS::SignalContext sc;
    std::thread         t;
    Stream(Bench& b, ETCS::Entity* mail)
    {
        sc.setParent(&b.ctx); sc.interrupt = &stop;
        t = std::thread([this, &b, mail] { mail->call(b.all, "Accounts.Letters", "MailRelay.Post", "", sc); });
    }
    ~Stream() { stop.store(1); ETCS::Cross(); t.join(); }
};

// The 26 letters and digits after "code is " / "code for ... is ".
std::string code_in(const std::string& mail)
{
    const size_t at = mail.find(" is ");
    if (at == std::string::npos) return {};
    std::string c = mail.substr(at + 4, 26);
    return c.find_first_not_of("abcdefghjkmnpqrstvwxyz0123456789") == std::string::npos ? c : std::string();
}

void cases(Bench& b)
{
    ETCS::Entity* right = b.secret("right horse");
    ETCS::Entity* wrong = b.secret("wrong horse");
    const std::string pw = "a long enough password";

    // 1. The whole way: invited, mailed over TLS, signed up with what came.
    {
        Relay r("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r), right);
        check(m != nullptr, "a relay opens with an address, a user and a Private");
        if (!m) return;
        Stream s(b, m);
        b.yes(b.all, "Invite", "'ann@example.org'");
        check(comes([&] { return r.count("DATA ") == 1; }), "an invitation asked for reaches the relay");
        const std::string mail = r.mail(0);
        check(r.count("AUTH PLAIN mailer@example.org") == 1 && r.count("MAIL FROM:<no-reply@example.org>") == 1
              && r.count("RCPT TO:<ann@example.org>") == 1, "signed in, from the sender set, to the one invited");
        check(mail.find("From: \"Example Accounts\" <no-reply@example.org>\r\n") != std::string::npos
              && mail.find("Subject: Your invitation\r\n") != std::string::npos && mail.find("Date: ") == 0
              && mail.find("Message-ID: <") != std::string::npos, "with the headers a mail has");
        check(mail.find("your account at example.org.") != std::string::npos, "and it says which site it is for");
        const std::string code = code_in(mail);
        check(!code.empty() && mail.find("{code}") == std::string::npos, "the code is in the mail, put in at the wire");
        ETCS::Entity* me = b.spawn("AccountProvider", "Member");
        b.call(me, "At", Bench::at(b.desk) + " example.org");
        const std::string c = Bench::at(b.secret(code)), p = Bench::at(b.secret(pw));
        check(b.yes(me, "SignUp", "'ann@example.org' " + c + " " + p), "and that code makes the account");
        check(comes([&] { return b.letters("SELECT count(*) FROM letters;") == "0"; }),
              "after which no letter waits");
        b.call(me, "SignOut");

        // A notice has no code: a new address is asked for.
        check(b.yes(me, "SignIn", "'ann@example.org' " + Bench::at(b.secret(pw))), "signed in again");
        check(b.yes(me, "NewAddress", "'ann@example.org' " + Bench::at(b.secret(pw)) + " 'ann2@example.org'"), "a move is asked for");
        check(comes([&] { return r.count("DATA ") == 3; }), "a code and a notice both go");
        check(r.count("RCPT TO:<ann2@example.org>") == 1 && r.count("RCPT TO:<ann@example.org>") == 2,
              "the code to the new address, the notice to the old");
    }

    // 2. Plain, raised by STARTTLS.
    {
        Relay r("starttls");
        ETCS::Entity* m = b.relay(Bench::url("smtp", r), right);
        std::string said;
        check(m && b.exchange(m, Bench::note("bob@example.org", "one\n.two\n..three\nend"), &said), "STARTTLS: the mail is taken");
        check(said.compare(0, 3, "250") == 0, "and the answer is the relay's last word");
        const std::string mail = r.mail(0);
        check(mail.find("one\r\n..two\r\n...three\r\nend\r\n") != std::string::npos,
              "a line that starts with a dot has it doubled, and every line ends CRLF");
    }

    // 3. AUTH LOGIN where that is all there is.
    {
        Relay r("login");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r), right);
        check(m && b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("AUTH LOGIN mailer@example.org") == 1,
              "a relay with AUTH LOGIN only is signed in to");
    }

    // 4. What is refused, and nothing sent.
    {
        Relay r("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r), right, nullptr);
        check(m && !b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("AUTH") == 0,
              "a certificate nothing vouches for: nothing is said to it");
    }
    {
        Relay r("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r, "127.0.0.1"), right);
        check(m && !b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("AUTH") == 0,
              "a certificate for another name: nothing is said to it");
    }
    {
        Relay r("noplain");
        ETCS::Entity* m = b.relay(Bench::url("smtp", r), right);
        check(m && !b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("AUTH") == 0 && r.count("MAIL") == 0,
              "no STARTTLS: neither the password nor the mail is sent in the clear");
    }
    {
        Relay r("inject");
        ETCS::Entity* m = b.relay(Bench::url("smtp", r), right);
        check(m && !b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("AUTH") == 0,
              "a line pushed in behind STARTTLS ends it");
    }
    {
        Relay r("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r), wrong);
        std::string said;
        check(m && !b.exchange(m, Bench::note("bob@example.org", "hi"), &said) && said.compare(0, 3, "535") == 0 && r.count("MAIL") == 0,
              "a wrong password is refused, and no mail follows");
        ETCS::Entity* good = b.relay(Bench::url("smtps", r), right);
        check(good && !b.exchange(good, Bench::note("nobody@example.org", "hi"), &said) && said.compare(0, 3, "550") == 0,
              "a recipient the relay refuses is not sent to");
        check(good && !b.exchange(good, "eve@example.org>\r\nRCPT TO:<x@example.org\nA note\n0\nhi") && r.count("RCPT TO:<x@") == 0,
              "an address that would end a line is refused before the relay is dialled");
        check(good && !b.exchange(good, "bob@example.org\nA note\r\nBcc: x@example.org\n0\nhi"), "and so is such a subject");
        check(good && !b.exchange(good, Bench::note("bob@example.org", "code {code}")), "a code asked for that nothing holds stops the mail");
        ETCS::Entity* bad = b.spawn("NetworkProvider", "MailRelay");
        check(!b.yes(bad, "Open", "smtps://localhost:1"), "with no sender set it does not open");
        check(!b.yes(bad, "SetSender", "'a@b.co' Eve\r\nBcc: x"), "nor a sender's name that would end a line");
        check(!b.yes(bad, "SetSender", "'not an address' x"), "a sender that is no address is refused");
    }

    // 5. A relay that will not take it: the letter is held, not tried again at once.
    {
        Relay down("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", down), wrong);
        Stream s(b, m);
        b.yes(b.all, "Invite", "'cat@example.org'");
        check(comes([&] { return down.count("AUTH") == 1; }), "the relay is tried");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        for (int i = 0; i < 20; ++i) ETCS::Cross();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(down.count("CONNECT") == 1, "once, however often the runtime is crossed");
        check(b.letters("SELECT sent FROM letters WHERE address='cat@example.org';") == "2",
              "and the letter is held");
        // The password set right: the next letter goes, and the held one with it.
        static_cast<Ephemeral_*>(wrong->getInterfacePointer("Ephemeral"))->Reset();
        ETCS::Buffer now; now.writeRaw("right horse", 11);
        static_cast<Private_*>(wrong->getInterfacePointer("Private"))->Receive(now);
        b.yes(b.all, "Invite", "'dan@example.org'");
        check(comes([&] { return down.count("DATA ") == 2; }), "once the relay takes one, the held one goes too");
        check(down.count("RCPT TO:<cat@example.org>") == 1 && down.count("RCPT TO:<dan@example.org>") == 1, "each to its own");
    }

    // 6. A signal ends a wait for a relay that says nothing.
    {
        Relay r("mute");
        ETCS::Entity* m = b.relay(Bench::url("smtp", r), right);
        ETCS::SignalFlag    stop{ 0 };
        ETCS::SignalContext sc;
        sc.setParent(&b.ctx); sc.interrupt = &stop;
        std::atomic<int> done{ 0 };
        std::thread t([&] { done = b.exchange(m, Bench::note("bob@example.org", "hi"), nullptr, &sc) ? 2 : 1; });
        check(comes([&] { return r.count("CONNECT") == 1; }), "it waits for the greeting");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(done == 0, "for as long as it takes");
        stop.store(1);
        ETCS::Cross();
        check(comes([&] { return done != 0; }) && done == 1, "until a signal ends it");
        t.join();
    }

    // 7. Shut, it sends nothing.
    {
        Relay r("tls");
        ETCS::Entity* m = b.relay(Bench::url("smtps", r), right);
        check(m && b.yes(m, "Close") && !b.exchange(m, Bench::note("bob@example.org", "hi")) && r.count("CONNECT") == 0,
              "a closed relay does not dial");
    }
}
}

int main()
{
    char tmp[] = "/tmp/etcs_mail_XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    dir = tmp;
    std::ofstream(dir + "/relay.py") << kRelay;
    const std::string cert = "openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=localhost "
                             "-addext subjectAltName=DNS:localhost -keyout " + dir + "/relay.key -out " + dir + "/relay.pem 2>/dev/null";
    if (std::system(cert.c_str()) != 0) { std::printf("[FAIL]  openssl made no certificate\n"); return 1; }
    {
        WIRE_CONTEXT();
        Bench b{ env, loader, ctx };
        b.rows = b.spawn("DatabaseProvider", "LocalDatabase");
        b.all  = b.spawn("AccountProvider", "Accounts");
        ETCS::Entity* probe = b.spawn("NetworkProvider", "MailRelay");
        if (!b.rows || !b.all || !probe) { std::printf("[FAIL]  a module did not load\n"); return 1; }
        b.desk = ETCS::make_typed_child("AccountProvider", "Desk", b.all, loader);
        b.call(b.rows, "Connect", dir + "/accounts.db");
        b.yes(b.all, "Use", Bench::at(b.rows));
        check(b.yes(b.all, "Open", "example.org"), "accounts open");
        cases(b);
        b.call(b.all, "Close");
    }
    ETCS::PendingUnloadRegistry::getInstance().join_all();   // wait out the modules' unload-recheck threads
    std::filesystem::remove_all(dir);
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
