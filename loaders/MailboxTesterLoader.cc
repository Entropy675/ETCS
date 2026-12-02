// MailboxTesterLoader.cc
//
// A MAILBOX IS A READER'S PLACE IN A RECORD (NetworkProvider/Mailbox.h). One
// ledger, two authors -- as a pair's ledger is -- and a mailbox for one of
// them. What is held to account:
//
//   1. MAIL IS WHAT ANOTHER WROTE, FROM WHEN THE MAILBOX WAS MADE. A line from
//      before it is no one's mail; the reader's own line is not its mail.
//   2. TAKING IS THE READER'S ACT. A line taken is gone from Due; taken twice,
//      or a line that is not its mail, is refused; the frontier passes it.
//   3. A REMINDER IS MAIL TO ONESELF, LATER. Remind +2 is not due now, and is
//      due two seconds on -- and Await, waiting, returns when it comes due:
//      the early beat.
//   4. PEGS COME DUE OUT OF ORDER. A line pegged an hour on stays while a
//      later one is taken: the frontier stops below it, the taken one is held
//      above it.
//   5. AWAIT WITH NOTHING COMING returns nothing when its seconds are up.
//   6. TWO COPIES AGREE, OR HAVE FORKED (Ledger.Compare): a copy fed the same
//      lines says the other's head is its own; one line apart, it says which
//      is ahead; a different line at the same place, that they forked.
//
//   ./Run_MailboxTesterLoader

#include "../ETCS.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <sstream>
#include <string>

static int g_fail = 0;
static void check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_fail;
}
static std::string verb(ETCS::Entity* e, const std::string& action, const std::string& args = "")
{
    ETCS::Buffer a(action.c_str()), d(args.c_str());
    e->call(a, d);
    return d.toString();
}
static double since(std::chrono::steady_clock::time_point t0)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

int main(int, char**)
{
    WIRE_CONTEXT();
    std::cout << "=== A reader's place in a record ===\n";

    ETCS::ExecutionContext c(&root, &ctx);
    {
        std::istringstream in(
            "spawn NetworkProvider::Ledger book\n"
            "book.Author(claude)\n");
        if (!ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/loaders/mailbox_book.etcs", c))
        { std::printf("FAILED (the book)\n"); return 1; }
    }
    auto entity = [&c](const char* n) { return ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), c.names[n].rid); };
    ETCS::Entity* book = entity("book");
    Record_* rec = book ? static_cast<Record_*>(book->getInterfacePointer(ETCS::Buffer("Record"))) : nullptr;
    if (!rec) { std::printf("FAILED (no record)\n"); return 1; }
    // Another author's line, as a linked guest's would be credited.
    auto from = [rec](const std::string& who, const std::string& line) { return rec->Append(who, line); };

    from("sibte", "before the mailbox");
    {
        std::istringstream in(
            "spawn NetworkProvider::Mailbox box\n"
            "box.Create(@book claude)\n");
        if (!ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/loaders/mailbox_box.etcs", c))
        { std::printf("FAILED (the mailbox)\n"); return 1; }
    }
    ETCS::Entity* box = entity("box");
    if (!box) { std::printf("FAILED (no mailbox)\n"); return 1; }

    // -- 1. what is mail --------------------------------------------------------
    std::cout << "\n-- 1. what is mail --\n";
    check(verb(box, "Mailbox.Due").empty(), "a line from before the mailbox is no one's mail");
    const uint64_t hello = from("sibte", "hello from the phone");
    const uint64_t reply = from("claude", "a reply");
    const std::string due = verb(box, "Mailbox.Due");
    std::printf("        (due: %s)\n", due.c_str());
    check(due == std::to_string(hello) + " sibte hello from the phone\n",
          "another's line is mail; the reader's own is not");

    // -- 2. taking ---------------------------------------------------------------
    std::cout << "\n-- 2. taking --\n";
    check(verb(box, "Mailbox.Take", std::to_string(reply)).find('1') == std::string::npos,
          "the reader's own line is refused: it is not its mail");
    check(verb(box, "Mailbox.Take", std::to_string(hello)).find('1') != std::string::npos
          && verb(box, "Mailbox.Take", std::to_string(hello)).find('1') == std::string::npos,
          "a line is taken once");
    check(verb(box, "Mailbox.Due").empty() && verb(box, "Mailbox.Frontier") == std::to_string(reply + 1) + " 0 0",
          "...and is gone from Due; the frontier passes it and the reader's own line");

    // -- 3. a reminder -----------------------------------------------------------
    std::cout << "\n-- 3. a reminder --\n";
    const std::string rseq = verb(box, "Mailbox.Remind", "+2 look at the build");
    check(!rseq.empty() && verb(box, "Mailbox.Due").empty(), "a reminder two seconds on is not due now");
    const auto t0 = std::chrono::steady_clock::now();
    const std::string woke = verb(box, "Mailbox.Await", "10");
    const double took = since(t0);
    std::printf("        (Await answered %s after %.1f s)\n", woke.c_str(), took);
    check(woke == "1" && took > 0.5 && took < 4.0, "Await returns when the reminder comes due, not when its seconds are up");
    const std::string d3 = verb(box, "Mailbox.Due");
    check(d3.find(" claude look at the build\n") != std::string::npos, "...and it is the reader's own line, as mail to itself");
    verb(box, "Mailbox.Take", rseq);

    // -- 4. pegs out of order -----------------------------------------------------
    std::cout << "\n-- 4. pegs out of order --\n";
    const long long later = static_cast<long long>(std::time(nullptr)) + 3600;
    const uint64_t pegged = from("sibte", "at " + std::to_string(later) + " in an hour");
    const uint64_t now = from("sibte", "right now");
    const std::string d4 = verb(box, "Mailbox.Due");
    check(d4 == std::to_string(now) + " sibte right now\n", "a line pegged an hour on is not due; the one after it is");
    check(verb(box, "Mailbox.Take", std::to_string(now)).find('1') != std::string::npos
          && verb(box, "Mailbox.Frontier") == std::to_string(pegged) + " 1 0",
          "taking the later line leaves the frontier below the pegged one, the taken line held above it");
    check(verb(box, "Mailbox.Take", std::to_string(pegged)).find('1') != std::string::npos,
          "a pegged line may be taken early, on purpose");
    check(verb(box, "Mailbox.Frontier") == std::to_string(now + 1) + " 0 0", "...and the frontier closes up past both");

    // -- 5. nothing coming ---------------------------------------------------------
    std::cout << "\n-- 5. nothing coming --\n";
    const auto t1 = std::chrono::steady_clock::now();
    const std::string none = verb(box, "Mailbox.Await", "1");
    check(none == "0" && since(t1) >= 0.9, "Await with nothing coming answers 0 when its second is up");

    // -- 6. two copies ------------------------------------------------------------
    std::cout << "\n-- 6. two copies --\n";
    {
        std::istringstream in("spawn NetworkProvider::Ledger a\nspawn NetworkProvider::Ledger b\n");
        ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/loaders/mailbox_copies.etcs", c);
        ETCS::Entity* a = entity("a");
        ETCS::Entity* b = entity("b");
        Record_* ra = a ? static_cast<Record_*>(a->getInterfacePointer(ETCS::Buffer("Record"))) : nullptr;
        Record_* rb = b ? static_cast<Record_*>(b->getInterfacePointer(ETCS::Buffer("Record"))) : nullptr;
        if (ra && rb)
        {
            for (const char* l : { "one", "two" }) { ra->Append("lugh", l); rb->Append("lugh", l); }
            check(verb(a, "Ledger.Compare", rb->Head()) == "same", "two copies fed the same lines hold one history");
            ra->Append("lugh", "three");
            check(verb(a, "Ledger.Compare", rb->Head()) == "ahead 3" && verb(b, "Ledger.Compare", ra->Head()) == "behind 2",
                  "one line apart, each says which is ahead");
            rb->Append("lugh", "three, said otherwise");
            check(verb(a, "Ledger.Compare", rb->Head()) == "forked" && verb(b, "Ledger.Compare", ra->Head()) == "forked",
                  "a different line at the same place: they have forked, both say so");
        }
        else check(false, "two copies");
    }

    verb(box, "Mailbox.Delete");
    verb(book, "Ledger.Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
