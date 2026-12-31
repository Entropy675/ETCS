// ChessTesterLoader.cc
//
// CHESS, FROM ONE BOARD TO SEVERAL RUNTIMES' WORTH, in one process and with no
// window (modules/ChessProvider):
//
//   1. the rules an act is judged by, and that a refused one leaves nothing
//   2. what ends a game, and who may put one away
//   3. the inputs handed over again are the same game
//   4. a board's presses, review and picker, and what they look like
//   5. a table of one's own: two runtimes' games over the site's hall, by the page's
//      own scripts (chess_host.etcs, chess_join.etcs)
//   6. a table whose host holds no side
//
//   ./Run_ChessTesterLoader
//
// No display and no GPU. Sections 5 and 6 use a port of this machine.

#include "../ETCS.h"
#include "../core/CommandExecutor.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static int g_fail = 0, g_pass = 0;
static void check(bool ok, const std::string& what)
{
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    std::fflush(stdout);
    ++(ok ? g_pass : g_fail);
}
static void same(const std::string& got, const std::string& want, const std::string& what)
{ check(got == want, what + (got == want ? "" : " -- got '" + got + "', not '" + want + "'")); }

static std::string verb(ETCS::Entity* e, const std::string& name, const std::string& args = "")
{
    ETCS::Buffer a((e->getSourceTag().toString() + "." + name).c_str()), d(args.c_str());
    e->call(a, d);
    std::string s = d.toString();
    while (!s.empty() && s.back() == '\n') s.pop_back();
    return s;
}
// One after the other, and what they answered.
static std::string both(std::initializer_list<std::string> said)
{
    std::string out;
    for (const std::string& s : said) out += (out.empty() ? "" : " ") + s;
    return out;
}
static std::string rid(ETCS::Entity* e) { return std::to_string(e->getRID()); }
static std::string act(ETCS::Entity* game, const std::string& what) { return verb(game, "Act", what); }
static std::string acts(ETCS::Entity* game, const std::vector<std::string>& all)
{
    for (const std::string& a : all) if (const std::string r = act(game, a); r != "ok") return a + ": " + r;
    return "ok";
}
static std::string word(const std::string& line, int n)
{
    std::istringstream in(line);
    std::string w;
    for (int i = 0; i <= n; ++i) w.clear(), in >> w;
    return w;
}
// Something another thread is about to make true. A tester's wait: it gives up, and
// the case fails, where the runtime itself would not.
static bool comes(const std::function<bool()>& is, int ms = 10000)
{
    for (int i = 0; i < ms / 2; ++i) { if (is()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    return is();
}

static const char* const START = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";

int main(int, char**)
{
    WIRE_CONTEXT();
    std::cout << "=== Chess ===\n";
    const auto game = [&] { return ETCS::spawn_entity("ChessProvider", "ChessGame", env, loader); };
    ETCS::Entity* g = game();
    if (!g) { std::printf("FAILED (could not spawn)\n"); return 1; }
    const auto entered = [](ETCS::Entity* e) { return etcs_environmental_of(e); };
    const auto put = [&](ETCS::Entity* e, const std::string& fen) { return act(e, "fen " + fen); };

    std::cout << "\n-- 1. the rules --\n";
    same(verb(g, "Fen"), START, "a new game is the starting position");
    same(verb(g, "Status"), "w ok white taken taken none player player", "...and one board for two");
    same(acts(g, { "move e2e4", "move e7e5", "move g1f3", "move b8c6" }), "ok", "four moves are taken");
    same(verb(g, "Fen"), "r1bqkbnr/pppp1ppp/2n5/4p3/4P3/5N2/PPPP1PPP/RNBQKB1R w KQkq - 2 3", "...and the position is the one they come to");
    {
        const std::string before = verb(g, "Hash");
        const uint64_t    head = entered(g)->EnteredHead();
        for (const char* bad : { "a1a5", "e4e4", "z9a5", "a9a5", "a1", "e4e5", "e7e6", "a1a5q", "" })
            same(act(g, std::string("move ") + bad), "ILLEGAL", std::string("refused: '") + bad + "'");
        same(act(g, "move"), "ILLEGAL", "...and a move that names none");
        same(act(g, "castle"), "NOT FOUND", "...and what is no act");
        for (const char* own : { "begin", "open", "leave", "join x" })
            check(act(g, own) != "ok", std::string("'") + own + "' is the session's word, and no act");
        check(verb(g, "Hash") == before && entered(g)->EnteredHead() == head, "what was refused is no input and left nothing");
    }
    // Refused because it uncovers the king, with an en passant standing: it still stands after.
    put(g, "4r2k/8/8/8/3pP3/8/8/4K3 b - e4 0 1");
    same(act(g, "move h8h7"), "ok", "a move that lets an en passant go by");
    same(word(verb(g, "Fen"), 3), "-", "...and it is gone");
    put(g, "7k/3p4/8/4P3/8/8/8/4K3 b - - 0 1");
    same(acts(g, { "move d7d5", "move e5d6" }), "ok", "a pawn taken in passing");
    same(word(verb(g, "Fen"), 0), "7k/8/3P4/8/8/8/8/4K3", "...is off the board");
    put(g, "4k3/8/8/8/3p4/8/4P3/4K2R w K - 0 1");
    same(acts(g, { "move e2e4", "move e8d8", "move e1g1" }), "ok", "a king two squares to the side castles");
    same(word(verb(g, "Fen"), 0) + word(verb(g, "Fen"), 3), "3k4/8/8/8/3pP3/8/8/5RK1-", "...and the rook is beside it");
    put(g, "4k2r/8/8/8/3p4/8/4P3/4K3 w k - 0 1");
    act(g, "move e2e4");
    same(word(verb(g, "Fen"), 3), "e4", "a pawn that can be taken in passing is named");
    act(g, "move e8g8");
    same(word(verb(g, "Fen"), 0) + word(verb(g, "Fen"), 3), "5rk1/8/8/8/3pP3/8/8/4K3-", "...and no more once black has castled instead");
    put(g, "4k3/8/8/8/3pP3/8/8/4K3 b - e3 0 1");
    same(both({ act(g, "move d4e3"), word(verb(g, "Fen"), 0) }), "ok 4k3/8/8/8/8/4p3/8/4K3", "a position that names the square it passed is read too");
    put(g, "7k/P7/8/8/8/8/8/K7 w - - 0 1");
    same(act(g, "move a7a8"), "WHICH PIECE", "a pawn at the end asks for its piece");
    same(act(g, "move a7a8k"), "WHICH PIECE", "...and is no king");
    same(act(g, "move a7a8n"), "ok", "...a knight if it is told");
    same(word(verb(g, "Fen"), 0) + word(verb(g, "Fen"), 1), "N6k/8/8/8/8/8/8/K7b", "...and then it is black's move");

    std::cout << "\n-- 2. the end of a game, and another --\n";
    verb(g, "Practice");
    same(verb(g, "Fen"), START, "practice is everything as made");
    acts(g, { "move f2f3", "move e7e5", "move g2g4", "move d8h4" });
    same(word(verb(g, "Status"), 1), "checkmate", "the fool's mate");
    same(verb(g, "IsActive"), "finished", "...ends the game");
    same(act(g, "move a2a3"), "GAME OVER", "...and nobody moves after it");
    same(verb(g, "Reset"), "ok", "a reset is a new game");
    same(verb(g, "IsActive") + " " + verb(g, "Fen"), std::string("active ") + START, "...undecided, from the start");
    same(put(g, "7k/5Q2/8/8/8/8/8/K7 b - - 0 1"), "ok", "a position is loaded");
    same(word(verb(g, "Status"), 1), "stalemate", "...which is stalemate");
    same(both({ put(g, "7k/8/8/8/8/8/8/KQ6 w - - 0 1"), verb(g, "IsActive") }), "ok active", "...and another one is not over");
    same(both({ act(g, "resign"), word(verb(g, "Status"), 1) }), "ok resign-white", "white resigns");
    same(both({ put(g, START), verb(g, "IsActive") }), "ok active", "a position loaded after that is a game again");
    for (const char* bad : { "", "hello", "8/8/8/8/8/8/8/8 w - - 0 1", "k7/8/8/8/8/8/8/8 w - - 0 1", "kk6/8/8/8/8/8/8/K7 w - - 0 1",
                             "k7/8/8/8/8/8/8/K6P w - - 0 1", "k7/8/8/8/8/8/K7 w - - 0 1", "k8/8/8/8/8/8/8/K7 w - - 0 1",
                             "k7/8/8/8/8/8/8/K7 x - - 0 1", "k7/8/8/8/8/8/8/K7 w xx - 0 1", "k7/8/8/8/8/8/8/K7 w - z9 0 1",
                             "k6R/8/8/8/8/8/8/K7 w - - 0 1" })
        same(put(g, bad), "INVALID", std::string("no position: '") + bad + "'");
    same(both({ act(g, "draw"), word(verb(g, "Status"), 1) }), "ok draw", "whoever plays both sides agrees with itself");
    for (int i = 0; i < 230; ++i) act(g, "say line " + std::to_string(i));
    check(verb(g, "Chat", "0").compare(0, 2, "0 ") != 0 && verb(g, "Chat", "100000").find("line") == std::string::npos,
          "what was said is kept to its last lines, and a page past them has none");
    {
        // From the first line kept to the last, page by page, none twice and none missing.
        std::string from = "0", all;
        for (int i = 0; i < 400; ++i)
        {
            const std::string p = verb(g, "Chat", from), next = word(p, 1);
            const size_t nl = p.find('\n');
            if (nl == std::string::npos) break;
            all += p.substr(nl + 1) + "\n";
            from = next;
        }
        bool in_order = true;
        for (int i = 30; i < 230; ++i) in_order = in_order && all.find(": line " + std::to_string(i) + "\n") != std::string::npos;
        check(in_order && all.find(": line 29\n") == std::string::npos && std::count(all.begin(), all.end(), '\n') == 200, "...read page by page, each is there once");
    }

    std::cout << "\n-- 3. the inputs again --\n";
    {
        ETCS::Entity *was = game(), *again = game();
        acts(was, { "move e2e4", "move c7c5", "say hello", "sit white" });
        verb(was, "Host", "ann");
        acts(was, { "move g1f3", "say mine", "move d7d5" });
        act(was, "resign");
        uint64_t place = 0;
        ETCS::Buffer one;
        for (uint64_t i = 0; entered(was)->Entered(i, place, one); ++i) entered(again)->Enter(one);
        same(verb(again, "Hash"), verb(was, "Hash"), "a game handed what entered another is that game");
        check(verb(again, "History", "1") == verb(was, "History", "1") && verb(again, "Chat") == verb(was, "Chat"), "...move by move, and word by word");
        same(verb(again, "Status", "ann"), "b resign-white white taken open none ann -", "...and who held what");
        same(both({ verb(again, "Host", "ann"), verb(again, "Status") }), "ok b resign-white white taken open none ann -", "hosted again it goes on as it stood");
        verb(was, "Practice");
        same(both({ verb(was, "Host", "player"), verb(was, "Status") }), "ok w ok viewer open open none - -", "a table opened frees both sides, whatever its host is called");
        same(verb(was, "Host", "a|b"), "refused", "...and that is one plain word");
        for (ETCS::Entity* e : { was, again }) verb(e, "Delete");
    }

    std::cout << "\n-- 4. the board --\n";
    {
        ETCS::Entity *play = game(), *board = ETCS::spawn_entity("ChessProvider", "ChessBoard", env, loader),
                     *face = ETCS::spawn_entity("RenderProvider", "CompositeDrawable2D", env, loader),
                     *shot = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader),
                     *menu = ETCS::spawn_entity("RenderProvider", "Menu", env, loader),
                     *probe = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
        if (!play || !board || !face || !shot || !menu || !probe) { std::printf("FAILED (could not spawn)\n"); return 1; }
        verb(face, "Create", "1024, 1024");
        verb(face, "SetRetain", "1");
        verb(shot, "Create", "1024, 1024");
        verb(menu, "Create", "368, 400");
        verb(menu, "SetPosition", "1032, 8");
        verb(board, "Create", rid(face));
        verb(board, "BindPanel", rid(menu));
        verb(board, "BindGame", rid(face));
        same(word(verb(board, "Report"), 0), "8/8/8/8/8/8/8/8", "what is no game is not shown as one");
        verb(board, "BindGame", rid(play));
        same(verb(board, "Report"), "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR live 0 0 w - - -", "a board shows its game");
        // A square's middle, as it is drawn with white at the bottom.
        const auto press = [&](const std::string& sq)
        { verb(board, "Press", std::to_string((sq[0] - 'a') * 128 + 64) + ", " + std::to_string(('8' - sq[1]) * 128 + 64)); return verb(board, "Report"); };
        const auto pixel = [&](int x, int y)
        {
            face->call(board, ETCS::Buffer("ChessBoard.ProducePixels"), ETCS::Buffer("CompositeDrawable2D.ConsumePixels"), ETCS::Buffer("once"), ctx);
            verb(face, "Draw", rid(shot));
            probe->call(shot, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
            return verb(probe, "At", rid(shot) + " " + std::to_string(x) + " " + std::to_string(y));
        };
        same(word(press("e2"), 5), "e2", "a press picks a piece");
        same(word(press("e2"), 5), "-", "...and again puts it down");
        same(word(press("e7"), 5), "-", "the other side's is not picked");
        press("e2"); press("d2");
        same(word(verb(board, "Report"), 5), "d2", "another of one's own is picked instead");
        same(pixel(3 * 128 + 2, 6 * 128 + 64), "201 180 88 255", "...with a gold outline");
        press("d4");
        same(verb(board, "Report"), "rnbqkbnr/pppppppp/8/8/3P4/8/PPP1PPPP/RNBQKBNR live 1 1 w - d4 -", "then a square is a move");
        same(pixel(4, 4), "232 226 213 255", "a light square is the classic page's");
        same(pixel(132, 4), "122 138 111 255", "...and a dark one");
        const std::string glow = pixel(3 * 128 + 1, 4 * 128 + 64);
        verb(board, "Frame", "220");
        check(pixel(3 * 128 + 1, 4 * 128 + 64) != glow, "where it landed pulses as the frames go by");
        verb(board, "Frame", "5000");
        const std::string rest = pixel(3 * 128 + 1, 4 * 128 + 64);
        verb(board, "Frame", "300");
        check(pixel(3 * 128 + 1, 4 * 128 + 64) == rest && rest != "122 138 111 255", "...and comes to rest in a glow");
        press("e7"); press("e2");
        check(verb(board, "Report").find(" illegal") != std::string::npos, "a move that is refused says so");
        press("e7"); press("e5");
        verb(board, "Key", "263");
        same(verb(board, "Report"), "rnbqkbnr/pppppppp/8/8/3P4/8/PPP1PPPP/RNBQKBNR back 1 2 w - d4 -", "the left arrow is a move back");
        same(pixel(4, 4), "139 139 139 255", "...and the board is grey");
        verb(board, "Key", "268");
        same(word(verb(board, "Report"), 2), "0", "Home is the first position");
        verb(board, "Key", "263");
        same(word(verb(board, "Report"), 2), "0", "...with nothing before it");
        verb(board, "Key", "262");
        same(word(verb(board, "Report"), 2), "1", "the right arrow is a move on");
        press("e2");
        same(word(verb(board, "Report"), 1) + word(verb(board, "Report"), 5), "live-", "a press takes it back to the game, and picks nothing");
        verb(board, "Control", "ply first");
        act(play, "move c2c4");
        same(word(verb(board, "Report"), 1) + word(verb(board, "Report"), 6), "livec4", "and so does a move that lands");
        same(pixel(4, 4), "232 226 213 255", "...in its colours");
        verb(board, "Control", "flip");
        same(word(verb(board, "Report"), 4), "b", "the board turned");
        same(pixel(4, 4), "232 226 213 255", "...h1 is light too");
        verb(board, "Control", "flip");

        put(play, "7k/P7/8/8/8/8/8/K7 w - - 0 1");
        press("a7"); press("b8");
        same(word(verb(board, "Report"), 7) + word(verb(board, "Report"), 5), "--", "a pawn that can't go there is asked nothing");
        press("a7"); press("a8");
        same(word(verb(board, "Report"), 7), "w", "a pawn at the end of its way: which piece?");
        same(pixel(4, 1000), "48 55 44 255", "...with the board under a veil");
        press("a1");
        same(word(verb(board, "Report"), 7) + word(verb(play, "Fen"), 0), "-7k/P7/8/8/8/8/8/K7", "a press beside them puts it away");
        press("a7"); press("a8");
        verb(board, "Press", "576, 512");                    // the third of the four: a bishop
        same(word(verb(play, "Fen"), 0), "B6k/8/8/8/8/8/8/K7", "a press on one is the move with it");

        // The panel's own controls, pressed where the menu says they are.
        const auto control = [&](const std::string& what)
        {
            for (int y = 12; y < 400; y += 6) for (int x : { 1130, 1175, 1380 })
                if (verb(menu, "Point", std::to_string(x) + ", " + std::to_string(y)) == what)
                { verb(board, "Press", std::to_string(x) + ", " + std::to_string(y)); return true; }
            return false;
        };
        check(control("resign press") && word(verb(play, "Status"), 1) == "resign-black", "the panel's resign");
        check(!control("resign press") && control("new press") && verb(play, "Fen") == START, "...is gone then, and its new game is one");
        act(play, "move e2e4");
        verb(board, "Report");
        check(control("ply prev") && word(verb(board, "Report"), 1) == "back" && control("live press") && word(verb(board, "Report"), 1) == "live", "...and it steps back, and to the game again");
        for (ETCS::Entity* e : { board, play, menu, shot, face, probe }) verb(e, "Delete");
    }
    {
        // The page's own two scripts: all of it on one canvas, and the board's picture
        // kept up by its stream.
        ETCS::ExecutionContext wire(&root, &ctx);
        std::istringstream in("spawn RenderProvider::CompositeDrawable2D screen\nscreen.Create(1408, 1024)\nscreen.spawn(RenderProvider::CompositeDrawable2D face)\n"
                              "spawn ChessProvider::ChessGame shown\nspawn ChessProvider::ChessBoard board\n"
                              "run ChessProvider/scripts/chess_play.etcs game=shown board=board screen=screen face=face\n"
                              "detach ChessProvider/scripts/chess_feed.etcs board=board face=face\n"
                              "spawn RenderProvider::ImageSurface shot\nshot.Create(1408, 1024)\nspawn ProbeProvider::PixelProbe probe\n");
        check(ETCS::run_script(in, ETCS::get_ace_root() + "/modules/chess_tester.etcs", wire), "chess_play.etcs lays the board out, and chess_feed.etcs draws it");
        const auto e = [&](const char* name) { return ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), wire.names[name].rid); };
        ETCS::Entity *screen = e("screen"), *shown = e("shown"), *shot = e("shot"), *probe = e("probe");
        if (!screen || !shown || !shot || !probe) { check(false, "...its names"); return 1; }
        const auto lit = [&](int x0, int y0, int w, int h)      // how many of the points there are not the ground's
        {
            verb(shot, "Clear", "0, 0, 0, 1");
            verb(screen, "Draw", rid(shot));
            probe->call(shot, ETCS::Buffer("ImageSurface.ProducePixels"), ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
            const auto at = [&](int x, int y) { return verb(probe, "At", rid(shot) + " " + std::to_string(x) + " " + std::to_string(y)); };
            const std::string ground = at(x0, y0);
            int n = 0;
            for (int y = y0; y < y0 + h; y += 2) for (int x = x0; x < x0 + w; x += 2) n += at(x, y) != ground;
            return n;
        };
        check(comes([&] { return lit(4 * 128 + 24, 6 * 128 + 24, 80, 80) > 50 && lit(4 * 128 + 24, 4 * 128 + 24, 80, 80) == 0; }), "a pawn on e2, and none on e4");
        const int quiet = lit(1032, 416, 360, 60);
        act(shown, "move e2e4");
        check(comes([&] { return lit(4 * 128 + 24, 6 * 128 + 24, 80, 80) == 0 && lit(4 * 128 + 24, 4 * 128 + 24, 80, 80) > 50; }), "a move, and it is drawn with nobody asking");
        check(quiet == 0 && comes([&] { return lit(1032, 416, 360, 60) > 50; }), "...and written beside the board");
        check(lit(1040, 16, 340, 60) > 50, "...under the controls");
        auto& scripts = ETCS::DetachedRegistry::getInstance();
        for (auto& [id, script] : scripts.list()) scripts.interrupt(id);
        check(comes([&] { return scripts.all_finished(); }), "...until it is told to stop");
        scripts.join_all();
        for (const char* n : { "board", "shown", "screen", "shot", "probe" }) if (ETCS::Entity* x = e(n)) verb(x, "Delete");
    }

#ifndef _WIN32   // Network has no Windows transport yet
    int port = 0;
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        ::close(fd);
    }
    auto& detached = ETCS::DetachedRegistry::getInstance();
    std::map<std::string, ETCS::Entity*> people;
    // A script of one runtime's, with everybody's game to be named in it.
    const auto run = [&](const std::string& text)
    {
        ETCS::ExecutionContext wire(&root, &ctx);
        for (const auto& [name, e] : people) wire.names[name] = ETCS::NameBinding{ e->getRID(), "ChessProvider", "ChessGame" };
        std::istringstream in(text);
        const bool ok = ETCS::run_script(in, ETCS::get_ace_root() + "/modules/chess_tester.etcs", wire);
        return ok ? wire.names : decltype(wire.names)();
    };
    const auto of = [&](const auto& names, const char* name)
    { const auto it = names.find(name); return it == names.end() ? nullptr : ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), it->second.rid); };
    const std::string site = "AddSite(ws://127.0.0.1:" + std::to_string(port) + "/link)\n";
    int scripts = 0;      // a script run as the root names globals: each has its own
    // By the page's own script, whose room and link last as long as this runs.
    const auto host = [&](const std::string& who, const std::string& game_of)
    {
        const std::string s = "host" + std::to_string(++scripts);
        verb(people[game_of], "Host", who);
        run("spawn NetworkProvider::Session " + s + "\n" + s + "." + site + s + ".SetName(" + who + ")\n"
            "run ChessProvider/scripts/chess_host.etcs game=" + game_of + " session=" + s + "\n");
    };
    // By the page's own script. The two streams it leaves are how that guest goes.
    const auto join = [&](const std::string& who, const std::string& name, const std::string& at)
    {
        std::vector<ETCS::RID> before, mine;
        for (auto& [id, script] : detached.list()) before.push_back(id);
        verb(people[who], "Join", name + " " + at);
        const std::string s = "guest" + std::to_string(++scripts);
        run("spawn NetworkProvider::Session " + s + "\n" + s + "." + site + s + ".SetName(" + name + ")\n" + s + ".Seek(" + at + ")\n"
            "run ChessProvider/scripts/chess_join.etcs game=" + who + " session=" + s + "\n");
        for (auto& [id, script] : detached.list())
            if (std::find(before.begin(), before.end(), id) == before.end()) mine.push_back(id);
        return mine;
    };
    const auto agree = [&](const std::vector<std::string>& who)
    {
        return comes([&]
        {
            const std::string h = verb(people[who[0]], "Hash");
            for (const std::string& w : who) if (verb(people[w], "Hash") != h) return false;
            return true;
        });
    };
    const auto status = [&](const std::string& who, int n) { return word(verb(people[who], "Status"), n); };
    const auto inputs = [&](const std::string& who) { return std::atoi(word(verb(people[who], "Hash"), 1).c_str()); };

    std::cout << "\n-- 5. a table of one's own --\n";
    ::setenv("ETCS_HUBS", "", 1);
    for (const char* n : { "ann", "bob", "cat", "ben", "table" }) people[n] = game();
    const auto web = run("spawn NetworkProvider::HttpServer web\nweb.SetPort(" + std::to_string(port) + ")\n"
                         "run NetworkProvider/scripts/hall.etcs web=web\nweb.Start()\n");
    const auto looks = run("spawn NetworkProvider::Session eve\neve." + site + "eve.SetName(eve)\n"
                           "spawn NetworkProvider::Peer eve_peer\nspawn NetworkProvider::Lobby eve_hall\neve.Hall(@eve_peer @eve_hall)\n");
    ETCS::Entity* hall = of(looks, "eve_hall");
    if (!hall) { check(false, "a hall to be found in"); return 1; }
    const auto listed = [&](const std::string& who) { return verb(hall, "Find", "chess").find(who) != std::string::npos; };

    act(people["ann"], "move e2e4");
    check(!listed("ann"), "nobody has a table yet");
    // The lines of chess_host.etcs, for the room and the link to be closed after.
    verb(people["ann"], "Host", "ann");
    const auto anns = run("spawn NetworkProvider::Session anns\nanns." + site + "anns.SetName(ann)\n"
                          "spawn NetworkProvider::Peer ann_peer\nspawn NetworkProvider::Lobby ann_hall\nanns.Hall(@ann_peer @ann_hall)\n"
                          "spawn NetworkProvider::Room ann_room\nann_room.Publish(game @ann Inputs Take)\nanns.Host(@ann_room @ann_hall chess)\n");
    check(comes([&] { return listed("ann"); }), "ann's table is in the hall when it is opened");
    acts(people["bob"], { "move a2a4", "move h7h5" });
    const auto bobs = join("bob", "bob", "ann");
    check(bobs.size() == 2 && comes([&] { return verb(people["ann"], "Here") == "bob"; }), "bob joins it by her name");
    check(agree({ "ann", "bob" }), "...and both have the same game");
    same(verb(people["bob"], "Status"), "b ok viewer open open none - -", "...the one she had begun, with both sides free");

    same(act(people["bob"], "move e7e5"), "sent", "bob answers her move");
    check(agree({ "ann", "bob" }) && comes([&] { return status("ann", 7) == "bob"; }), "...and sits as black by it");
    int n = inputs("ann");
    same(act(people["ann"], "move g1f3"), "ok", "ann moves");
    check(comes([&] { return inputs("bob") == n + 1; }) && agree({ "ann", "bob" }) && status("bob", 6) == "ann", "...one input, and both have the same game");

    same(act(people["bob"], "move e5e3"), "ILLEGAL", "bob is told of a move that is none before it is sent");
    n = inputs("ann");
    check(!entered(people["ann"])->Enter(ETCS::Buffer("bob move e5e3")), "sent, the host refuses it");
    check(!entered(people["ann"])->Enter(ETCS::Buffer("cat move b8c6")), "...and one for a side somebody else holds");
    check(!entered(people["ann"])->Enter(ETCS::Buffer(("cat fen " + std::string(START)).c_str())) && !entered(people["ann"])->Enter(ETCS::Buffer("cat reset")),
          "...and a reset or a position of whoever holds no side");
    check(inputs("ann") == n && agree({ "ann", "bob" }), "...and none of it entered the game");
    {
        // A guest that says what it likes: it never hears the game, so nothing on its side refuses it.
        verb(people["cat"], "Join", "cat ann");
        std::istringstream wild("detach ChessProvider/scripts/chess_emit.etcs game=cat far=ann\n");
        run(wild.str());
        check(comes([&] { return verb(people["ann"], "Here") == "bob\ncat"; }), "cat is here, and hears nothing");
        const std::string fen = verb(people["ann"], "Fen");
        for (const char* w : { "move e2e4", "move b8c6", "reset", "leave", "begin", "open", "join 1", "resign", "say hello" }) act(people["cat"], w);
        check(comes([&] { return verb(people["ann"], "Chat", "8").find("cat: hello") != std::string::npos; }), "what it says over the game is said");
        check(verb(people["ann"], "Fen") == fen && status("ann", 6) == "ann" && status("ann", 7) == "bob" && word(verb(people["ann"], "Here"), 1) == "cat", "...and nothing else it said was taken");
        verb(people["cat"], "Leave");
        check(comes([&] { return verb(people["ann"], "Here") == "bob"; }), "...and it goes when it leaves");
    }
    {
        // The stream from the host lost and opened again: what was heard is not taken twice.
        verb(people["cat"], "Join", "cat ann");
        run("detach ChessProvider/scripts/chess_emit.etcs game=cat far=ann\n");
        const auto follow = [&]
        {
            run("detach ChessProvider/scripts/chess_follow.etcs far=ann game=cat\n");
            ETCS::RID id = 0;
            for (auto& [one, script] : detached.list()) id = one;
            return id;
        };
        const auto first = follow();
        check(agree({ "ann", "cat" }) && comes([&] { return verb(people["cat"], "Here") == "ann"; }), "cat follows the game after all");
        detached.interrupt(first);
        check(comes([&] { return verb(people["cat"], "Here").empty(); }), "...and loses it");
        act(people["ann"], "say still there?");
        follow();
        check(agree({ "ann", "cat" }) && verb(people["cat"], "Chat", "0") != "", "...and has it again, whole, when it follows again");
        verb(people["cat"], "Leave");
        check(comes([&] { return verb(people["ann"], "Here") == "bob"; }), "...and goes");
    }
    check(agree({ "ann", "bob" }), "ann and bob still have the same game");
    check(status("ann", 3) == "taken" && status("ann", 4) == "taken" && status("bob", 3) == "taken" && status("bob", 4) == "taken", "both sides are taken, on both");

    act(people["bob"], "draw");
    check(comes([&] { return status("ann", 5) == "theirs"; }) && comes([&] { return status("bob", 5) == "mine"; }), "bob offers a draw");
    act(people["ann"], "decline");
    check(comes([&] { return status("bob", 5) == "none"; }), "...and ann declines it");
    act(people["bob"], "resign");
    check(comes([&] { return status("ann", 1) == "resign-black" && status("bob", 1) == "resign-black"; }), "bob resigns, and both say so");
    verb(people["bob"], "Leave");
    check(comes([&] { return status("ann", 4) == "open" && verb(people["ann"], "Here").empty(); }), "bob leaves, and black is free");
    same(act(people["bob"], "say hello?"), "NOT AT A TABLE", "...and his copy is only to look at");
    verb(people["ann"], "Leave");
    for (const char* e : { "ann_room", "ann_peer" }) if (ETCS::Entity* x = of(anns, e)) verb(x, "Delete");
    check(comes([&] { return !listed("ann"); }), "ann closes her table, and it is gone from the hall");
    same(both({ act(people["ann"], "reset"), act(people["ann"], "move d2d4") }), "ok ok", "...and she plays on alone");

    std::cout << "\n-- 6. a table whose host holds no side --\n";
    host("table1", "table");
    check(comes([&] { return listed("table1"); }), "the site's table is in the hall");
    verb(people["ann"], "Practice");
    const auto anns_streams = join("ann", "ann", "table1");
    join("ben", "ben", "table1");
    check(comes([&] { return verb(people["table"], "Here") == "ann\nben"; }) && agree({ "table", "ann", "ben" }), "ann and ben come to it");
    act(people["ann"], "sit white");
    act(people["ben"], "sit black");
    check(agree({ "table", "ann", "ben" }) && comes([&] { return status("ann", 6) == "ann" && status("ann", 7) == "ben"; }), "ann sits as white and ben as black");
    act(people["ann"], "move d2d4");
    check(comes([&] { return status("ben", 0) == "b"; }) && act(people["ben"], "move d7d5") == "sent" && comes([&] { return status("ann", 0) == "w"; }), "a move each");
    check(agree({ "table", "ann", "ben" }), "...and all three have the same game");
    same(act(people["table"], "reset"), "NOT YOUR SEAT", "the host itself puts away no game it is not in");
    act(people["ann"], "resign");
    check(comes([&] { return status("table", 1) == "resign-white"; }), "ann resigns, and the host has the outcome");
    // Gone without a word: their streams ended, as a page that is closed does it.
    for (const auto& id : anns_streams) detached.interrupt(id);
    verb(people["ben"], "Leave");
    check(comes([&] { return verb(people["table"], "Here").empty() && status("table", 3) + status("table", 4) == "openopen"; }), "both go, one without a word, and both sides are free");
    same(act(people["table"], "reset"), "ok", "a game that is over is anybody's to put away");
    check(verb(people["table"], "Fen") == START && listed("table1"), "...and the table is as new, and still in the hall");

    // A host deleted with a guest at it, and a guest with its host's streams open.
    people["host"] = game();
    verb(people["host"], "Host", "host");
    for (const char* who : { "bob", "cat" })
    {
        verb(people[who], "Join", std::string(who) + " host");
        run(std::string("detach ChessProvider/scripts/chess_follow.etcs far=host game=") + who + "\n"
            "detach ChessProvider/scripts/chess_emit.etcs game=" + who + " far=host\n");
    }
    check(comes([&] { return verb(people["host"], "Here") == "bob\ncat"; }) && agree({ "host", "bob", "cat" }), "two at another table");
    verb(people["cat"], "Delete"); people.erase("cat");
    check(comes([&] { return verb(people["host"], "Here") == "bob"; }), "a guest that is deleted has left");
    verb(people["host"], "Delete"); people.erase("host");
    check(comes([&] { return verb(people["bob"], "Here").empty() && act(people["bob"], "sit white") == "NOT AT A TABLE"; }), "...and whoever followed a host that is hears no more of it");

    for (auto& [name, e] : people) verb(e, "Leave");
    for (auto& [id, script] : detached.list()) detached.interrupt(id);
    check(comes([&] { return detached.all_finished(); }), "every stream ends");
    detached.join_all();
    if (ETCS::Entity* w = of(web, "web")) verb(w, "Delete");
    for (auto& [name, e] : people) verb(e, "Delete");
#endif
    verb(g, "Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d ok, %d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_pass, g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
