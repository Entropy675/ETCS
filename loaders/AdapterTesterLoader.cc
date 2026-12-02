// AdapterTesterLoader.cc
//
// WHAT DRAWS IS SAID (RenderProvider's Instance.Adapter). After the device is
// asked for -- and, natively, the best kind of device picked: a discrete GPU,
// then an integrated one, a CPU implementation only when there is nothing else
// -- the Instance says what actually draws:
//
//   gpu <name>        a hardware device
//   software <name>   a device, but a CPU implementation (llvmpipe, lavapipe,
//                     SwiftShader): on the CPU after all, a degraded render
//   cpu               no device: the host raster
//
// Whichever this machine has, the answer is one of the three, and agrees with
// whether the Instance came up. A test run can then say which it ran on.
//
//   ./Run_AdapterTesterLoader

#include "../ETCS.h"

#include <cstdio>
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

int main(int, char**)
{
    WIRE_CONTEXT();
    std::cout << "=== What draws ===\n";
    ETCS::ExecutionContext c(&root, &ctx);
    std::istringstream in("spawn RenderProvider::Instance gpu\n");
    if (!ETCS::run_script(in, std::string(ETCS_ACE_ROOT) + "/loaders/adapter.etcs", c))
    { std::printf("FAILED (the instance)\n"); return 1; }
    ETCS::Entity* gpu = ETCS::etcs_resolve_rid_anywhere(&ETCS::getLoader(), c.names["gpu"].rid);
    if (!gpu) { std::printf("FAILED (no instance)\n"); return 1; }

    check(verb(gpu, "Instance.Adapter") == "cpu", "before it is created, nothing draws but the host raster");
    verb(gpu, "Instance.Create");
    const std::string a = verb(gpu, "Instance.Adapter");
    std::printf("        (this machine: %s)\n", a.c_str());
    const bool hw = a.rfind("gpu ", 0) == 0, sw = a.rfind("software ", 0) == 0, none = a == "cpu";
    check((hw && a.size() > 4) || (sw && a.size() > 9) || none,
          "after, it says gpu or software with the device's name, or cpu");
    check(none == !gpu->hasTag("active"), "...and cpu exactly when no device came up");

    verb(gpu, "Instance.Delete");
    ETCS::PendingUnloadRegistry::getInstance().join_all();
    std::printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
