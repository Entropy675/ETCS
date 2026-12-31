// AccountTesterLoader.cc
//
// Accounts, asked the way a person's side asks and the way a thief would. Each
// case is a claim the module makes about itself (modules/AccountProvider).
// A Member does what a person does; what a Member would not send is made here
// from the same key functions (Keys.h) and put to the Desk as it is.
//
// Needs AccountProvider.so, DatabaseProvider.so, ShellProvider.so and
// NetworkProvider.so beside the binary. No mail is sent: a letter is read as the
// mail leaf would read it.

#include "../ETCS.h"
#include "../core/CommandExecutor.h"
#define ETCS_MONOCYPHER_IMPLEMENTATION
#include "../modules/AccountProvider/AccountProvider/Keys.h"

#include <algorithm>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <pty.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{
using namespace etcs_account;

int g_pass = 0, g_fail = 0;
void check(bool ok, const std::string& what)
{
    std::printf("[%s]  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}
void same(const std::string& got, const std::string& want, const std::string& what)
{ check(got == want, what + (got == want ? "" : " -- got '" + got + "'")); }

// A tester's wait for another thread: it gives up, and the case fails.
bool comes(const std::function<bool()>& is, int seconds = 10)
{
    for (int i = 0; i < seconds * 200 && !is(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return is();
}

const std::string kSite = "example.org";

struct Bench
{
    ETCS::ExecutionContext& env;
    ETCS::ExecSource&       src;
    ETCS::SignalContext&    ctx;
    std::string             file;
    ETCS::Entity *rows = nullptr, *all = nullptr, *desk = nullptr;

    ETCS::Entity* spawn(const char* m, const char* t) { return ETCS::spawn_entity(m, t, env, src); }
    ETCS::Buffer raw(ETCS::Entity* e, const std::string& verb, const std::string& bytes)
    {
        ETCS::Buffer b;
        b.writeRaw(bytes.data(), bytes.size());
        e->call(ETCS::Buffer((e->getSourceTag().toString() + "." + verb).c_str()), b, ctx);
        return b;
    }
    std::string call(ETCS::Entity* e, const std::string& verb, const std::string& arg = "")
    {
        std::string s = raw(e, verb, arg).toString();
        while (!s.empty() && (s.back() == ' ' || s.back() == '\n')) s.pop_back();
        return s;
    }
    bool yes(ETCS::Entity* e, const std::string& verb, const std::string& arg = "") { return call(e, verb, arg) == "1"; }
    std::string ask(const std::string& verb, const std::string& bytes) { return raw(desk, verb, bytes).toString(); }

    static std::string at(ETCS::Entity* e) { return std::to_string(e->getRID()); }
    // A Private that holds `s`, as if it had been typed.
    ETCS::Entity* secret(const std::string& s)
    {
        static ETCS::Entity* pool[4] = {};
        static size_t next = 0;
        ETCS::Entity*& e = pool[next++ % 4];
        if (!e) e = spawn("ShellProvider", "SecretPrompt");
        call(e, "Reset");
        ETCS::Buffer b;
        b.writeRaw(s.data(), s.size());
        static_cast<Private_*>(e->getInterfacePointer("Private"))->Receive(b);
        return e;
    }
    ETCS::Entity* member()
    {
        ETCS::Entity* m = spawn("AccountProvider", "Member");
        call(m, "At", at(desk) + " " + kSite);
        return m;
    }
    bool signIn(ETCS::Entity* m, const std::string& a, const std::string& pw) { return yes(m, "SignIn", "'" + a + "' " + at(secret(pw))); }
    bool byCode(ETCS::Entity* m, const char* verb, const std::string& a, const std::string& code, const std::string& pw)
    {
        const std::string c = at(secret(code)), p = at(secret(pw));
        return yes(m, verb, "'" + a + "' " + c + " " + p);
    }
    std::string query(const std::string& sql) { return call(rows, "Query", sql); }
    ETCS::Entity* child(ETCS::Entity* e, const char* type, size_t* count = nullptr)
    {
        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
        e->getTypedChildren(kids);
        ETCS::Entity* found = nullptr;
        size_t n = 0;
        for (auto& [t, r] : kids) if (t == ETCS::Buffer(type)) { ++n; found = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), r); }
        if (count) *count = n;
        return found;
    }

    struct Mail { std::string to, subject, body, code; };
    // The next letter, read and taken as the mail leaf does. Empty when none waits.
    Mail mail(bool taken = true)
    {
        Mail m;
        const ETCS::RID rid = std::strtoull(call(all, "NextLetter").c_str(), nullptr, 10);
        ETCS::Entity* l = rid ? ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), rid) : nullptr;
        if (!l) return m;
        m.to = call(l, "To"); m.subject = call(l, "Subject"); m.body = call(l, "Body");
        ETCS::Buffer c;
        if (static_cast<Private_*>(l->getInterfacePointer("Private"))->Reveal(c)) m.code = c.toString();
        call(l, "Sent", taken ? "1" : "0");
        return m;
    }
    std::string invite(const std::string& a) { yes(all, "Invite", "'" + a + "'"); return mail().code; }
};

// A side that is not a Member: it holds keys and sends what it likes.
struct Hand
{
    KeyPair password, session;
    std::string address;
    Hand(const std::string& a, const std::string& pw) : address(a) { password.from_password(kSite, a, pw.data(), pw.size()); session.fresh(); }
    static std::string sealed(const char* verb, Fields f, std::vector<const KeyPair*> keys, const std::string& site = kSite)
    {
        const Digest d = digest(site, verb, f.s);
        for (auto* k : keys) f.add(k->sign(d));
        return f.s;
    }
    Fields in(const Key& key) const { Fields f; f.add(address_hash(kSite, address)).add(key).add(Kind::Page).add(Key{}); return f; }
    std::string signIn() const { return sealed("SignIn", in(session.pub()), { &password, &session }); }
    Fields counted(uint64_t at) const { Fields f; f.add(session.pub()).add(at); return f; }
};

int free_port()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
    socklen_t len = sizeof a;
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    ::close(fd);
    return ntohs(a.sin_port);
}

// The status a WebSocket upgrade of that path is answered with, `more` being
// its other headers.
std::string upgrade(int port, const std::string& path, const std::string& more)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    std::string got;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0)
    {
        const std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port)
            + "\r\nUpgrade: websocket\r\nConnection: close\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
              "Sec-WebSocket-Version: 13\r\n" + more + "\r\n\r\n";
        (void)!::write(fd, req.data(), req.size());
        char buf[64];
        while (got.size() < 12)
        {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) break;
            got.append(buf, static_cast<size_t>(n));
        }
    }
    ::close(fd);
    return got.size() < 12 ? "closed" : got.substr(9, 3);
}

// SecretPrompt at a terminal of its own: this binary again, on the far side of
// a pty, says what it holds by its length and a hash.
int prompted(const char* way)
{
    WIRE_CONTEXT();
    ETCS::Entity* e = ETCS::spawn_entity("ShellProvider", "SecretPrompt", env, loader);
    ETCS::Buffer b("passphrase");
    e->call("SecretPrompt.Ask", b, ctx);
    ETCS::Buffer held;
    static_cast<Private_*>(e->getInterfacePointer("Private"))->Reveal(held);
    Key h;
    hash(held.toString(), h);
    std::printf("ANSWER %s %s %zu %s\n", way, b.toString().c_str(), held.written, hex(h).substr(0, 16).c_str());
    std::fflush(stdout);
    return 0;
}
std::string at_terminal(const char* self, const char* way, const std::string& typed, std::string& seen)
{
    int tty = -1;
    const pid_t pid = ::forkpty(&tty, nullptr, nullptr, nullptr);
    if (pid == 0) { ::execl("/proc/self/exe", self, "prompt", way, nullptr); ::_exit(127); }
    bool sent = false;
    char buf[4096];
    for (ssize_t n; (n = ::read(tty, buf, sizeof buf)) > 0; )
    {
        seen.append(buf, static_cast<size_t>(n));
        if (!sent && seen.find("passphrase: ") != std::string::npos) { sent = true; (void)!::write(tty, typed.data(), typed.size()); }
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::close(tty);
    const size_t a = seen.find("ANSWER ");
    return a == std::string::npos ? std::string() : seen.substr(a, seen.find_first_of("\r\n", a) - a);
}

void prompt_cases(const char* self)
{
    const std::string secret = "tr0ub4dor and three";
    Key h;
    hash(secret, h);
    std::string seen;
    same(at_terminal(self, "line", secret + "x\x7f\n", seen), "ANSWER line 1  19 " + hex(h).substr(0, 16), "a line typed at the prompt is held, a character taken back");
    check(seen.find("tr0ub4dor") == std::string::npos, "and nothing of it is shown or logged");
    seen.clear();
    check(at_terminal(self, "empty", "\n", seen).compare(0, 15, "ANSWER empty 0 ") == 0, "an empty line is refused");
    seen.clear();
    check(at_terminal(self, "ctrl-c", "abc\x03", seen).compare(0, 16, "ANSWER ctrl-c 0 ") == 0, "Ctrl-C ends it with nothing held");
    seen.clear();
    check(at_terminal(self, "long", std::string(300, 'a') + "\n", seen).compare(0, 14, "ANSWER long 0 ") == 0, "a line longer than a Buffer is refused");
}

void cases(Bench& b)
{
    const std::string ann = "ann@example.org", bob = "bob@example.org";
    const std::string pw = "correct horse battery", pw2 = "another long password", pw3 = "a third long password";

    // 1. The host opens it.
    check(!b.yes(b.all, "Open", kSite), "Accounts does not open without its rows");
    check(!b.yes(b.all, "Use", b.at(b.desk)), "and takes no stranger that does not speak SQL");
    check(b.yes(b.all, "Use", b.at(b.rows)) && b.yes(b.all, "Open", kSite), "with a database it opens for a site");

    // 2. Sign-up.
    ETCS::Entity* a1 = b.member();
    check(!b.byCode(a1, "SignUp", ann, "abcdefghjkmnpqrstvwxyzabcd", pw), "nobody signs up without an invitation");
    check(!b.yes(b.all, "Invite", "'not an address'"), "an invitation goes to an address");
    check(b.yes(b.all, "Invite", "'Ann@Example.org'"), "the host invites one");
    const Bench::Mail in = b.mail();
    same(in.to, ann, "its letter goes there, in the address's one spelling");
    check(in.code.size() == 26 && in.body.find("{code}") != std::string::npos && in.body.find(in.code) == std::string::npos,
          "the code is Private, and the body only says where it goes");
    check(b.mail().to.empty(), "one invitation is one letter");
    check(!b.byCode(a1, "SignUp", ann, in.code, "short"), "a short password is refused on the person's side");
    check(b.byCode(a1, "SignUp", ann, in.code, pw) && b.yes(a1, "IsOpen"), "the code and a password make an account, signed in");
    same(b.call(b.all, "Count"), "1", "there is one account");
    const std::string who = b.call(a1, "Who");
    check(who.size() == 32, "it has an id");
    ETCS::Entity* a2 = b.member();
    check(!b.byCode(a2, "SignUp", ann, in.code, pw), "a code works once");
    check(!b.yes(b.all, "Invite", "'" + ann + "'"), "an address with an account is not invited again");
    ETCS::Entity* acc = b.child(b.all, "Account");
    check(acc && b.child(acc, "Login") && b.child(acc, "SessionKey"), "the login and the key stand under the account");
    check(b.child(acc, "SessionKey")->hasTag(ETCS::Buffer("page")), "and the key says it is a page's");

    // 3. Sign-in.
    check(b.signIn(a2, ann, pw), "the password signs in from somewhere else");
    same(b.call(a2, "Who"), who, "to the same account");
    ETCS::Entity* a3 = b.member();
    check(!b.signIn(a3, ann, pw2) && !b.yes(a3, "IsOpen"), "a wrong password does not");
    check(!b.signIn(a3, "nobody@example.org", pw), "nor does an address nobody has");
    ETCS::Entity* lost = b.member();
    b.call(lost, "At", b.at(b.desk) + " elsewhere.example");
    check(!b.signIn(lost, ann, pw), "nor the right password for another site");
    {
        ETCS::Entity* s = b.secret(pw);
        b.call(a3, "SignIn", "'" + ann + "' " + b.at(s));
        check(b.call(s, "IsActive") == "0", "the prompt that held the password is empty once it is used");
        b.call(a3, "SignOut");
    }

    // 4. What was sent is no use to whoever copies it.
    Hand h(ann, pw);
    const std::string once = h.signIn();
    check(b.ask("SignIn", once).compare(0, 3, "ok ") == 0, "a sign-in made by hand is one like any other");
    same(b.ask("SignIn", once), "refused", "a copy of it is refused");
    {
        Hand thief(ann, "a wrong password");
        same(b.ask("SignIn", thief.signIn()), "refused", "a key the password did not make is refused");
        KeyPair own; own.fresh();
        KeyPair theirs; theirs.fresh();
        same(b.ask("SignIn", Hand::sealed("SignIn", h.in(theirs.pub()), { &h.password, &own })), "refused",
             "someone else's session key cannot be signed in without its secret half");
        same(b.ask("SignIn", Hand::sealed("SignOut", h.in(own.pub()), { &h.password, &own })), "refused", "a signature for another verb is refused");
        same(b.ask("SignIn", Hand::sealed("SignIn", h.in(own.pub()), { &h.password, &own }, "elsewhere.example")), "refused", "and one for another site");
        same(b.ask("SignIn", std::string(10, 'x')), "refused", "and bytes that are no request");
        same(b.ask("SignIn", ""), "refused", "and none at all");
        same(b.ask("SignIn", once + "x"), "refused", "and a request with a byte too many");
    }
    const std::string end = Hand::sealed("SignOut", h.counted(5), { &h.session });
    KeyPair other; other.fresh();
    same(b.ask("SignOut", Hand::sealed("SignOut", h.counted(4), { &other })), "refused", "a request signed by another key is refused");
    same(b.ask("SignOut", end), "ok", "a key signs its own end");
    same(b.ask("SignOut", end), "refused", "and that was the last it was good for");
    same(b.ask("SignIn", once), "refused", "a key that has ended is not signed in again");
    {
        Hand g(ann, pw);
        b.ask("SignIn", g.signIn());
        Fields f = g.counted(7); f.add(Key{ 1 });
        const std::string one = Hand::sealed("EndKey", f, { &g.session });
        same(b.ask("EndKey", one), "ok", "a request with a higher count is taken");
        same(b.ask("EndKey", one), "refused", "a copy of it is not");
        Fields low = g.counted(6); low.add(Key{ 1 });
        same(b.ask("EndKey", Hand::sealed("EndKey", low, { &g.session })), "refused", "nor is a lower count");
        Fields np = g.counted(8); np.add(other.pub());
        same(b.ask("ChangePassword", Hand::sealed("ChangePassword", np, { &g.session })), "refused", "being signed in is not enough to change the password");
        Fields na = g.counted(9); na.add(other.pub()).raw("thief@example.org", 17);
        same(b.ask("NewAddress", Hand::sealed("NewAddress", na, { &g.session })), "refused", "nor the address");
        check(b.mail().to.empty(), "and no letter goes out for it");
        // 5. A lost key is ended from another.
        same(b.call(b.all, "Whose", hex(g.session.pub())), who, "the host can ask whose a live key is");
        check(b.yes(a2, "EndOthers"), "one key ends all the others");
        same(b.call(b.all, "Whose", hex(g.session.pub())), "", "a lost one with them");
        check(b.yes(a1, "IsOpen") && !b.yes(a1, "EndOthers"), "and one that does not know it yet is refused");
        b.call(a1, "SignOut");
        check(b.yes(a2, "EndOthers"), "while the one that asked goes on");
        size_t keys = 0; b.child(acc, "SessionKey", &keys);
        check(keys == 1, "and one key stands under the account");
    }

    // 6. Twenty misses.
    {
        Hand guess(ann, "guess guess guess");
        for (int i = 0; i < 19; ++i) { guess.session.fresh(); b.ask("SignIn", guess.signIn()); }
        check(b.signIn(a1, ann, pw), "nineteen misses do not shut a login, and a sign-in clears them");
        b.call(a1, "SignOut");
        for (int i = 0; i < 20; ++i) { guess.session.fresh(); b.ask("SignIn", guess.signIn()); }
        check(!b.signIn(a1, ann, pw), "twenty in a row do, against the right password too");
        check(b.yes(a2, "EndOthers"), "a key signed in before goes on");
        const Bench::Mail m = b.mail();
        check(m.to == ann && m.code.size() == 26 && b.mail().to.empty(), "one letter goes to the owner");
        for (int i = 0; i < 20; ++i) { guess.session.fresh(); b.ask("SignIn", guess.signIn()); }
        check(b.mail().to.empty(), "twenty more send none");
        check(b.byCode(a1, "NewPassword", ann, m.code, pw2), "its code sets a new password and signs in");
        check(!b.yes(a2, "EndOthers"), "which ends every key from before");
        b.call(a2, "SignOut");
        check(!b.signIn(a3, ann, pw) && b.signIn(a3, ann, pw2), "the old password is no good and the new one is");
        b.call(a3, "SignOut");
        Hand none("nobody@example.org", "guess guess guess");
        for (int i = 0; i < 25; ++i) { none.session.fresh(); b.ask("SignIn", none.signIn()); }
        check(b.mail().to.empty(), "misses at an address nobody has send no letter");
    }

    // 7. Forgotten.
    {
        same(b.ask("Forgot", ann), b.ask("Forgot", "nobody@example.org"), "asking for a reset gives one answer, whoever is there");
        const Bench::Mail m1 = b.mail();
        check(m1.to == ann && b.mail().to.empty(), "one letter goes, to the address that has an account");
        b.ask("Forgot", ann);
        const Bench::Mail m2 = b.mail();
        check(m2.code != m1.code && !b.byCode(a3, "NewPassword", ann, m1.code, pw3), "a newer code puts the older one out");
        b.ask("Forgot", ann);
        const Bench::Mail m3 = b.mail();
        for (int i = 0; i < 5; ++i) b.ask("Forgot", ann);
        check(m3.to == ann && b.mail().to.empty(), "after three no more are sent until one is used");
        check(!b.byCode(a3, "SignUp", ann, m3.code, pw3), "a reset code makes no account");
        check(b.byCode(a3, "NewPassword", ann, m3.code, pw), "the last code works");
        check(!b.yes(a1, "EndOthers"), "and ended the key of the password before");
        b.call(a1, "SignOut");
        b.ask("Forgot", ann);
        const Bench::Mail m4 = b.mail();
        check(m4.to == ann, "used, so another can be asked for");
        check(b.signIn(a1, ann, pw) && !b.byCode(a2, "NewPassword", ann, m4.code, pw3), "signing in puts out a code that was asked for");
    }

    // 8. A new password, knowing the old.
    {
        const auto change = [&](const std::string& now, const std::string& next)
        { const std::string p = b.at(b.secret(now)), q = b.at(b.secret(next)); return b.yes(a1, "ChangePassword", "'" + ann + "' " + p + " " + q); };
        check(!change(pw3, pw2), "changing the password needs the one in use");
        check(change(pw, pw2) && b.yes(a1, "EndOthers"), "with it, it changes, and the key that asked goes on");
        check(!b.yes(a3, "EndOthers"), "the others end");
        b.call(a3, "SignOut");
    }

    // 9. A new address.
    {
        const std::string next = "ann@new.example";
        const auto move = [&](const std::string& p, const std::string& to) { return b.yes(a1, "NewAddress", "'" + ann + "' " + b.at(b.secret(p)) + " '" + to + "'"); };
        check(!move(pw, next) && b.mail().to.empty(), "moving needs the password in use");
        check(move(pw2, next), "with it, a move is asked for");
        Bench::Mail m = b.mail(), n = b.mail();
        check(m.to == next && m.code.size() == 26 && n.to == ann && n.code.empty(), "a code goes to the new address and a notice to the old");
        check(b.signIn(a2, ann, pw2), "nothing has moved yet");
        {
            // Asked by hand, taken once.
            Hand x(ann, pw2);
            b.ask("SignIn", x.signIn());
            Fields f = x.counted(1); f.add(Key{ 9 }).raw(next.data(), next.size());
            const std::string r = Hand::sealed("NewAddress", f, { &x.password });
            same(b.ask("NewAddress", r), "ok", "a move asked for by hand is one like any other");
            m = b.mail(); n = b.mail();
            check(b.ask("NewAddress", r) == "refused" && b.mail().to.empty(), "a copy of it is refused, and sends nothing");
        }
        // Whoever knew the password asked for it; the owner sets a new one.
        b.ask("Forgot", ann);
        check(b.byCode(a3, "NewPassword", ann, b.mail().code, pw3), "the owner sets a new password meanwhile");
        check(!b.yes(a2, "ConfirmAddress", b.at(b.secret(m.code))), "and the code to move is no good any more");
        for (auto* e : { a1, a2, a3 }) b.call(e, "SignOut");
        check(b.signIn(a1, ann, pw3) && move(pw3, next), "asked for again by the owner");
        m = b.mail(); b.mail();
        const std::string old_reset = (b.ask("Forgot", ann), b.mail().code);
        check(b.yes(a1, "ConfirmAddress", b.at(b.secret(m.code))), "the code moves the account");
        check(b.yes(a1, "EndOthers"), "the key that was signed in still is");
        check(!b.byCode(a3, "NewPassword", next, old_reset, pw), "a reset code sent to the old address is no good");
        check(!b.signIn(a2, ann, pw3) && b.signIn(a2, next, pw3), "it signs in at the new address and not at the old");
        same(b.call(a2, "Who"), who, "and is the same account");
        // An address that is taken.
        const std::string c = b.invite(bob);
        check(!b.byCode(a3, "NewPassword", bob, c, pw), "an invitation sets nobody's password");
        {
            Hand x(bob, pw);
            Id id; KeyPair code, own;
            code_from(c.data(), c.size(), id);
            code.from_code(kSite, id);
            own.fresh();
            Fields f; f.raw(code.pub().data(), sizeof(Id)).add(x.password.pub()).add(x.session.pub()).add(Kind::Page).add(Key{});
            same(b.ask("SignUp", Hand::sealed("SignUp", f, { &code, &own })), "refused", "nor does it sign in a key whose secret half is not there");
        }
        check(b.byCode(a3, "SignUp", bob, c, pw), "someone else signs up");
        same(b.call(b.all, "Count"), "2", "and there are two");
        check(b.yes(a1, "NewAddress", "'" + next + "' " + b.at(b.secret(pw3)) + " '" + bob + "'") && b.mail().to.empty(),
              "a move to an address with an account sends nothing, and says nothing of it");
        b.call(a3, "SignOut"); b.call(a1, "SignOut"); b.call(a2, "SignOut");
    }

    // 10. Sixteen keys, and which one gives way.
    {
        std::vector<std::unique_ptr<Hand>> hands;
        for (int i = 0; i < 17; ++i)
        {
            hands.emplace_back(new Hand(bob, i ? "x" : pw));
            Hand& x = *hands.back();
            if (i) x.password.take(hands[0]->password.seed());
            b.ask("SignIn", x.signIn());
            // The first is used again before the last arrives.
            if (i == 15) { Fields f = hands[0]->counted(1); f.add(Key{ 1 }); b.ask("EndKey", Hand::sealed("EndKey", f, { &hands[0]->session })); }
        }
        check(!b.call(b.all, "Whose", hex(hands[0]->session.pub())).empty(), "with sixteen keys, one more keeps the first, which was used");
        check(b.call(b.all, "Whose", hex(hands[1]->session.pub())).empty(), "and ends the one unused the longest");
        same(b.query("SELECT count(*) FROM session_keys WHERE ended=0 AND account=(SELECT account FROM logins WHERE address='" + bob + "')"), "16", "sixteen are live");
        check(b.signIn(a3, bob, pw) && b.yes(a3, "EndOthers"), "all but one end together");
    }

    // 11. Loaders and epochs.
    {
        const std::string e1(64, 'a'), e2(64, 'b');
        ETCS::Entity* l = b.member();
        b.call(l, "Loader", e1);
        check(!b.signIn(l, bob, pw), "a loader's key needs an epoch that is open");
        check(b.yes(b.all, "Epoch", e1) && b.signIn(l, bob, pw), "in one, it signs in");
        check(!b.yes(l, "Renew", e2), "it is not renewed into one that is not open");
        check(b.yes(b.all, "Epoch", e2) && b.yes(l, "Renew", e2) && b.yes(l, "EndKey") == false, "into one that is, it is");
        ETCS::Entity* k = b.member();
        b.call(k, "Loader", e1);
        check(b.signIn(k, bob, pw) && b.yes(b.all, "EndEpoch", e1), "the host ends an epoch");
        check(!b.yes(k, "EndOthers") && !b.yes(k, "Renew", e2), "and its loaders' keys end with it");
        check(!b.yes(b.all, "Epoch", e1), "an epoch that has ended does not open again");
        check(b.yes(l, "EndOthers"), "the renewed one goes on");
        b.call(l, "SignOut"); b.call(k, "SignOut"); b.call(a3, "SignOut");
        Hand page(bob, pw);
        KeyPair next; next.fresh();
        Key e; unhex(e2, e);
        b.ask("SignIn", page.signIn());
        Fields f = page.counted(1); f.add(next.pub()).add(e);
        same(b.ask("Renew", Hand::sealed("Renew", f, { &page.session, &next })), "refused", "a page's key is not renewed into a loader's");
        same(b.ask("SignOut", Hand::sealed("SignOut", page.counted(1), { &page.session })), "ok", "and is as it was");
    }

    // 12. The host shuts an account.
    {
        const std::string next = "ann@new.example";
        check(b.signIn(a1, next, pw3), "signed in");
        ETCS::Entity* mine = b.child(b.all, "Account");
        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
        b.all->getTypedChildren(kids);
        for (auto& [t, r] : kids)
            if (t == ETCS::Buffer("Account"))
                if (ETCS::Entity* e = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), r); e && b.child(e, "SessionKey")) mine = e;
        check(b.yes(mine, "Close") && !b.yes(a1, "EndOthers") && !b.signIn(a2, next, pw3), "a shut account takes no key and no password");
        check(b.yes(mine, "Open") && b.yes(a1, "EndOthers") && b.signIn(a2, next, pw3), "opened again, it does");
        ETCS::Entity* login = b.child(mine, "Login");
        check(login && b.yes(login, "Close") && !b.signIn(a3, next, pw3) && b.yes(a1, "EndOthers"), "a shut login takes no password, and its keys go on");
        b.call(a2, "SignOut");
        check(b.yes(login, "Open") && b.signIn(a2, next, pw3), "until it is opened");
        ETCS::Entity* k = b.child(mine, "SessionKey");
        size_t before = 0, after = 0;
        b.child(mine, "SessionKey", &before);
        check(k && b.yes(k, "Close"), "the host ends one key");
        b.child(mine, "SessionKey", &after);
        check(before == 2 && after == 1, "which goes from the tree");
        check(b.yes(b.desk, "Close") && !b.signIn(a3, next, pw3) && b.yes(b.desk, "Open") && b.signIn(a3, next, pw3), "a shut desk refuses everyone");
        b.call(a1, "SignOut"); b.call(a2, "SignOut");
    }

    // 13. Closed and opened again.
    {
        const std::string cat = "cat@example.org";
        b.yes(b.all, "Invite", "'" + cat + "'");
        const std::string gone = b.mail(false).code;     // the relay did not take it
        check(b.call(b.all, "NextLetter") == "0", "a letter the relay did not take is held, not handed out again at once");
        b.yes(b.all, "Invite", "'eve@example.org'");
        const Bench::Mail other = b.mail();
        const Bench::Mail again = b.mail(false);
        check(other.to == "eve@example.org" && again.to == cat && again.code != gone,
              "it goes again, with another code, once the relay has taken one");
        const std::string held = again.to;
        check(b.yes(b.all, "Close") && !b.yes(a3, "EndOthers"), "closed, nothing is asked of it");
        size_t n = 9; b.child(b.all, "Account", &n);
        check(n == 0 && !b.child(b.all, "Letter"), "and nothing of anyone's stands there");
        check(!b.yes(b.all, "Open", "another.example"), "it opens for the site it was made for only");
        check(b.yes(b.all, "Open", kSite) && b.yes(a3, "EndOthers"), "opened again, a key that was signed in still is");
        const Bench::Mail m = b.mail();
        check(held == cat && m.to == cat && m.code != gone && m.code != again.code,
              "and one still held when it opens again is written again, with another code");
        check(!b.byCode(a1, "SignUp", cat, gone, pw) && b.byCode(a1, "SignUp", cat, m.code, pw), "and only that one works");
        b.call(a1, "SignOut");
    }

    // 14. The stream of letters sleeps until there is one.
    {
        ETCS::SignalFlag    stop{ 0 };
        ETCS::SignalContext sc;
        sc.setParent(&b.ctx); sc.interrupt = &stop;
        // Any consumer will do; this one takes whatever comes.
        ETCS::Entity* sink = b.spawn("DatabaseProvider", "BlobRecord");
        std::thread t([&] { sink->call(b.all, "Accounts.Letters", "BlobRecord.Fill", "", sc); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        b.yes(b.all, "Invite", "'dan@example.org'");
        check(comes([&] { return b.child(b.all, "Letter") != nullptr; }), "a letter asked for while the stream sleeps is written at once");
        stop.store(1);
        ETCS::Cross();
        t.join();
        check(true, "and a signal ends the stream");
        ETCS::Entity* l = b.child(b.all, "Letter");
        check(l && b.yes(l, "Sent", "1") && !b.child(b.all, "Letter"), "a letter that was sent goes");
    }

    // 15. Many at once.
    {
        std::vector<std::thread> ts;
        std::atomic<int> in{ 0 }, wrong{ 0 };
        Hand base(bob, pw);
        for (int i = 0; i < 12; ++i) ts.emplace_back([&, i]
        {
            Hand x(bob, "x");
            x.password.take(base.password.seed());
            if (b.ask("SignIn", x.signIn()).compare(0, 3, "ok ") == 0) ++in;
            for (uint64_t n = 1; n <= 20; ++n)
            {
                Fields f = x.counted(n); f.add(Key{ 1 });
                const std::string r = Hand::sealed("EndKey", f, { &x.session });
                const bool first = b.ask("EndKey", r) == "ok", again = b.ask("EndKey", r) == "ok";
                if (!first || again) ++wrong;
            }
        });
        for (auto& t : ts) t.join();
        check(in == 12 && wrong == 0, "twelve at once sign in and ask twenty times each, and every copy is refused");
    }

    // 16. Neither the rows nor the file hold anything that signs in.
    {
        b.yes(b.all, "Invite", "'eve@example.org'");
        const Bench::Mail m = b.mail();
        Id code; code_from(m.code.data(), m.code.size(), code);
        KeyPair k; k.from_code(kSite, code);
        Hand x(bob, pw);
        b.ask("SignIn", x.signIn());
        std::ifstream f(b.file, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(f)), {});
        const auto has = [&](const void* p, size_t n) { return bytes.find(std::string(static_cast<const char*>(p), n)) != std::string::npos; };
        check(has(k.pub().data(), 32) && has(x.session.pub().data(), 32), "the file holds the public halves");
        check(!has(pw.data(), pw.size()) && !has(m.code.data(), m.code.size()) && !has(code.data(), code.size())
              && !has(k.seed().data(), 32) && !has(x.password.seed().data(), 32) && !has(x.session.seed().data(), 32),
              "and no password, code or secret half");
    }

    // 17. What an account owns is the host's to give.
    const std::string fay = "fay@example.org", gus = "gus@example.org";
    ETCS::Entity *f1 = b.member(), *g1 = b.member();
    check(b.byCode(f1, "SignUp", fay, b.invite(fay), pw) && b.byCode(g1, "SignUp", gus, b.invite(gus), pw), "two more sign up");
    same(b.call(f1, "Owned"), "", "a new account owns nothing");
    check(!b.yes(b.all, "Grant", "'nobody@example.org' PaintProvider"), "nothing is granted to an address nobody has");
    check(!b.yes(b.all, "Grant", "'" + fay + "' \"not a name\""), "a module goes by one plain word");
    check(b.yes(b.all, "Grant", "'" + fay + "' PaintProvider") && b.yes(b.all, "Grant", "'" + fay + "' PaintProvider"),
          "a grant stands, and saying it twice changes nothing");
    check(b.yes(b.all, "Grant", "'" + fay + "' KartProvider made"), "one can be made, not bought");
    same(b.call(b.all, "Owns", "'" + fay + "'"), "KartProvider (made), PaintProvider (bought)", "the host can ask what an account owns");
    same(b.call(f1, "Owned"), "KartProvider PaintProvider", "and the account is told the names");
    same(b.call(g1, "Owned"), "", "no one else is");
    {
        for (int i = 0; i < 9; ++i) b.yes(b.all, "Grant", "'" + gus + "' a_module_with_quite_a_long_name_" + std::string(1, char('a' + i)));
        const std::string all = b.call(g1, "Owned");
        check(all.size() > 0 && all.size() < 255 && all.compare(0, 31, "a_module_with_quite_a_long_name") == 0,
              "a list too long for one answer is asked for in parts, and said as far as it fits");
    }
    {
        Hand x(fay, pw);
        b.ask("SignIn", x.signIn());
        Fields f = x.counted(1); f.add(uint64_t(0));
        const std::string one = Hand::sealed("Owned", f, { &x.session });
        same(b.ask("Owned", one), "ok 0 KartProvider PaintProvider", "the desk answers a live key");
        same(b.ask("Owned", one), "refused", "and not a copy of the request");
    }

    // 18. Password and mailbox both lost: what is owned moves, on the host's word.
    {
        check(!b.yes(b.all, "Recover", "'" + fay + "' 'nobody@example.org'") && !b.yes(b.all, "Recover", "'" + fay + "' '" + fay + "'")
              && !b.yes(b.all, "Settle", "'" + fay + "' '" + gus + "'"), "a recovery needs two accounts, and settling needs a recovery");
        const std::string new1 = "hal@example.org";
        ETCS::Entity* h1 = b.member();
        check(b.byCode(h1, "SignUp", new1, b.invite(new1), pw), "the person makes a new account");
        const std::string token = b.call(f1, "Token", "ws://" + kSite + "/link/hall");
        check(token.size() == 192, "a signed-in member has a token for its own site");
        same(b.call(f1, "Token", "ws://elsewhere.example/link/hall"), "", "and none for another");
        check(b.yes(b.all, "Recover", "'" + fay + "' '" + new1 + "'"), "the host starts a recovery");
        const Bench::Mail m = b.mail();
        check(m.to == fay && m.subject == "Your account is being recovered", "the old address is told");
        check(!b.signIn(b.member(), fay, pw) && b.call(f1, "Owned").empty(), "and the old account is shut meanwhile");
        check(!b.yes(b.all, "Settle", "'" + fay + "' '" + gus + "'"), "it settles on the account it was started for");
        check(b.yes(b.all, "Settle", "'" + fay + "' '" + new1 + "'"), "and settles");
        same(b.call(b.all, "Owns", "'" + new1 + "'"), "KartProvider (moved), PaintProvider (moved)", "what was owned has moved");
        same(b.call(b.all, "Owns", "'" + fay + "'"), "", "and left the old account");
        check(!b.yes(b.all, "Settle", "'" + fay + "' '" + new1 + "'") && !b.signIn(b.member(), fay, pw), "once, and the old one stays shut");
        check(b.yes(b.all, "Recover", "'" + new1 + "' '" + gus + "'"), "another is started");
        b.mail();
        check(b.yes(b.all, "Cancel", "'" + new1 + "'") && !b.yes(b.all, "Settle", "'" + new1 + "' '" + gus + "'") && b.signIn(b.member(), new1, pw),
              "and called off: the account is open again and keeps what it owns");
        same(b.call(b.all, "Owns", "'" + new1 + "'"), "KartProvider (moved), PaintProvider (moved)", "all of it");
    }

    // 19. A room for those signed in, over a real server.
    {
        ETCS::Entity* rows = b.spawn("DatabaseProvider", "LocalDatabase");
        ETCS::Entity* all  = b.spawn("AccountProvider", "Accounts");
        ETCS::Entity* desk = ETCS::make_typed_child("AccountProvider", "Desk", all, b.src);
        b.call(rows, "Connect", b.file + ".rooms");
        b.yes(all, "Use", b.at(rows)); b.yes(all, "Open", "localhost");
        const int port = free_port();
        ETCS::Entity* web = b.spawn("NetworkProvider", "HttpServer");
        b.call(web, "SetPort", std::to_string(port));
        ETCS::Entity* hub  = ETCS::make_typed_child("NetworkProvider", "LinkHub", web, b.src);
        ETCS::Entity* open = ETCS::make_typed_child("NetworkProvider", "LinkHub", web, b.src);
        b.call(open, "SetPrefix", "open");
        check(b.yes(hub, "Require", b.at(desk)), "a hub takes a desk");
        b.call(web, "Start");
        ETCS::Entity* room = b.spawn("NetworkProvider", "Room");
        b.call(room, "SetName", "hall");
        check(b.yes(room, "Host", b.at(hub) + " hall") && b.yes(room, "Host", b.at(open) + " lobby"), "a room on each hub");

        const std::string url = "ws://127.0.0.1:" + std::to_string(port);
        const auto peer = [&](const char* name) { ETCS::Entity* p = b.spawn("NetworkProvider", "Peer"); b.call(p, "SetName", name); return p; };
        ETCS::Entity* stranger = peer("stranger");
        check(!b.yes(stranger, "Open", url + "/link/hall"), "one not signed in is not taken");
        check(b.yes(stranger, "Open", url + "/open/lobby"), "while a hub with no desk takes anyone");
        same(b.call(room, "Whose", "stranger"), "", "who is nobody");

        ETCS::Entity* me = b.spawn("AccountProvider", "Member");
        b.call(me, "At", b.at(desk) + " localhost");
        const std::string ian = "ian@example.org";
        b.yes(all, "Invite", "'" + ian + "'");
        std::string code;
        {
            const ETCS::RID rid = std::strtoull(b.call(all, "NextLetter").c_str(), nullptr, 10);
            ETCS::Entity* l = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), rid);
            ETCS::Buffer c;
            if (l && static_cast<Private_*>(l->getInterfacePointer("Private"))->Reveal(c)) code = c.toString();
            if (l) b.call(l, "Sent", "1");
        }
        check(b.byCode(me, "SignUp", ian, code, pw), "a member of this site");
        ETCS::Entity* guest = peer("ian");
        check(b.yes(guest, "As", b.at(me)) && b.yes(guest, "Open", url + "/link/hall"), "as that member, the hub takes the link");
        same(b.call(room, "Whose", "ian"), b.call(me, "Who"), "and the room knows whose guest it is");

        const std::string token = b.call(me, "Token", url + "/link/hall");
        const std::string here = "127.0.0.1:" + std::to_string(port);
        same(upgrade(port, "/link/hall", "Cookie: etcs-in=" + token), "101", "a page's cookie does the same");
        same(upgrade(port, "/link/hall", "Cookie: a=1; etcs-in=" + token + "; b=2\r\nOrigin: http://" + here), "101",
             "among other cookies, from a page of this server");
        check(upgrade(port, "/link/hall", "Cookie: etcs-in=" + token + "\r\nOrigin: http://elsewhere.example") != "101",
              "and not from another server's page");
        std::string other = token; other[100] = other[100] == '0' ? '1' : '0';
        check(upgrade(port, "/link/hall", "Cookie: etcs-in=" + other) != "101", "nor with a signature that is off by one");
        check(upgrade(port, "/link/hall", "Cookie: etcs-in=zz") != "101", "nor with what is no token");

        // A room hosted from elsewhere is told who, by the hub.
        ETCS::Entity* away = b.spawn("NetworkProvider", "Room");
        b.call(away, "SetName", "away");
        b.call(away, "HostVia", url + "/link/away");
        ETCS::Entity* caller = peer("caller");
        check(b.yes(caller, "As", b.at(me)) && comes([&] { return b.yes(caller, "IsOpen") || b.yes(caller, "Open", url + "/link/away"); }),
              "the hub takes a member to a room hosted elsewhere");
        same(b.call(away, "Whose", "caller"), b.call(me, "Who"), "which is told whose guest it is");
        ETCS::Entity* other_stranger = peer("other");
        check(!b.yes(other_stranger, "Open", url + "/link/away"), "and no stranger is brought to it");
        b.yes(caller, "Close");

        b.yes(guest, "Close");
        b.call(me, "SignOut");
        check(upgrade(port, "/link/hall", "Cookie: etcs-in=" + token) != "101", "once signed out, the token is worth nothing");
        ETCS::Entity* late = peer("late");
        check(b.yes(late, "As", b.at(me)) && !b.yes(late, "Open", url + "/link/hall"), "nor is the member taken");
        b.yes(stranger, "Close");
        b.call(web, "Stop");
        b.call(all, "Close");
    }

    // Not a case: how long a refusal takes and how long asking for a reset does,
    // for an address with an account and for one with none, turn about.
    {
        const char* who[2] = { bob.c_str(), "nobody@example.org" };
        std::vector<double> in[2], reset[2];
        const auto took = [&](std::vector<double>& t, const char* verb, const std::string& r)
        {
            const auto at = std::chrono::steady_clock::now();
            b.ask(verb, r);
            t.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - at).count());
        };
        Hand x[2] = { { who[0], "guess guess guess" }, { who[1], "guess guess guess" } };
        for (int i = 0; i < 600; ++i)
        {
            const int k = i / 2 % 2 ? 1 - i % 2 : i % 2;
            x[k].session.fresh();
            took(in[k], "SignIn", x[k].signIn());
            took(reset[k], "Forgot", who[k]);
        }
        const auto mid = [](std::vector<double>& t) { std::sort(t.begin(), t.end()); return t[t.size() / 2]; };
        std::printf("[note]  medians of 300: a refusal takes %.0f us with an account and %.0f us with none, a reset %.0f and %.0f\n",
                    mid(in[0]), mid(in[1]), mid(reset[0]), mid(reset[1]));
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 3 && std::string(argv[1]) == "prompt") return prompted(argv[2]);
    prompt_cases(argv[0]);

    char dir[] = "/tmp/etcs_accounts_XXXXXX";
    if (!::mkdtemp(dir)) return 1;
    {
        WIRE_CONTEXT();
        Bench b{ env, loader, ctx, std::string(dir) + "/accounts.db" };
        b.rows = b.spawn("DatabaseProvider", "LocalDatabase");
        b.all  = b.spawn("AccountProvider", "Accounts");
        if (!b.rows || !b.all) { std::printf("[FAIL]  a module did not load\n"); return 1; }
        b.desk = ETCS::make_typed_child("AccountProvider", "Desk", b.all, loader);
        b.call(b.rows, "Connect", b.file);
        cases(b);
    }
    ETCS::PendingUnloadRegistry::getInstance().join_all();   // wait out the modules' unload-recheck threads
    std::filesystem::remove_all(dir);
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
