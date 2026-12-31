// RenderProviderTesterLoader.cc
//
// End-to-end exercise of the RenderProvider surface against a real
// WindowProvider window, in the shape a 2D editor actually uses it:
//
//   Window                        the OS window
//     └── Surface                 [Surface + Presentable + Resizable]
//   ImageSurface  x2              layers, CPU-backed
//   PixelProbe                    the reading end of a layer's pixel stream
//
// Layers are painted CPU-side (Clear/DrawRect on an ImageSurface), one is
// composited onto the other on the CPU (ImageSurface.Blit -- layer onto
// layer), and the result is composited onto the window surface on the GPU
// (Surface.Blit -- upload + textured quad). Same call name at both levels;
// which one you get depends only on which surface you call it on.
//
// Every node here is reached through its verbs, and a layer's bytes are read
// off its pixel stream (ImageSurface.ProducePixels) by a probe type that says
// what arrived -- so this binary needs no module's internal headers, only the
// tag/action names below.
//
// Runs headless: Xvfb supplies the X server, Mesa's lavapipe supplies a
// software Vulkan device, so the whole path (surface -> swapchain ->
// render pass -> upload -> pipeline -> submit -> present) is exercised for
// real without a GPU or a physical display.
//
//   Xvfb :99 -screen 0 1024x768x24 &
//   DISPLAY=:99 ./Run_RenderProviderTesterLoader 60
//
// argv[1] -- frames to render (default 60). argv[2] -- the shader directory,
// which is otherwise FOUND rather than assumed: the documented cwd is the ETCS
// root (same convention run_website.etcs uses for ./www), but the suite runs
// every loader from bin/ on purpose -- REPLTesterLoader execvp's './etcs' and
// only resolves there -- so a root-relative default made this the one test the
// suite could not run. It did not fail either: surface creation with no shaders
// to compile does not come back, so a wrong cwd showed up as a 240-second HANG
// with no output after the module load. Trying both is two lines; the hang
// itself is a separate defect and still there for whoever calls with a genuinely
// bad path.

#include "../ETCS.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

namespace {
// Present means the vertex shader this test actually needs is readable there.
bool shaders_at(const std::string& dir)
{
    std::ifstream probe(dir + "blit.vert.spv");
    return probe.good();
}
}

int main(int argc, char** argv)
{
    const uint32_t frames = (argc > 1) ? static_cast<uint32_t>(std::atoi(argv[1])) : 60;
    std::string shader_dir = "modules/RenderProvider/shaders/";
    if (argc > 2)
        shader_dir = argv[2];
    else if (!shaders_at(shader_dir) && shaders_at("../" + shader_dir))
        shader_dir = "../" + shader_dir;

    WIRE_CONTEXT();

    ETCS::Entity* window = ETCS::spawn_entity("WindowProvider", "Window", env, loader);
    if (!window)
    {
        std::cerr << "Failed to load WindowProvider:Window\n";
        return 1;
    }
    window->call("Window.Create", "800 600 RenderProvider Test", ctx);
    std::cout << "Window RID:" << window->getRID() << "\n";

    ETCS::Entity* instance = ETCS::spawn_entity("RenderProvider", "Instance", env, loader);
    if (!instance)
    {
        std::cerr << "Failed to load RenderProvider:Instance\n";
        window->call("Window.Delete", "", ctx);
        return 1;
    }
    instance->call("Instance.Create", "", ctx);
    std::cout << "Instance RID:" << instance->getRID() << "\n";

    // Child of the window, not a root spawn: Surface::Create walks
    // getParent() for the native handle, so the parent link IS the binding
    // between a surface and the window it draws into.
    ETCS::Entity* surface = ETCS::make_typed_child("RenderProvider", "Surface", window, loader);
    if (!surface)
    {
        std::cerr << "Failed to attach RenderProvider:Surface to the window\n";
        instance->call("Instance.Delete", "", ctx);
        window->call("Window.Delete", "", ctx);
        return 1;
    }

    const std::string createArgs = std::to_string(instance->getRID()) + " " + shader_dir;
    surface->call("Surface.Create", createArgs.c_str(), ctx);
    std::cout << "Surface RID:" << surface->getRID() << " (created with: " << createArgs << ")\n";

    // --- the layer stack -------------------------------------------------
    // Root spawns, not children of anything: a layer has no owner in the
    // scene-graph sense, it is just an addressable region of pixels that
    // whoever is compositing knows the RID of.

    ETCS::Entity* base = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    ETCS::Entity* overlay = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
    if (!base || !overlay)
    {
        std::cerr << "Failed to spawn RenderProvider:ImageSurface layers\n";
        surface->call("Surface.Delete", "", ctx);
        instance->call("Instance.Delete", "", ctx);
        window->call("Window.Delete", "", ctx);
        return 1;
    }

    base->call("ImageSurface.Create", "320 240", ctx);
    base->call("ImageSurface.Clear", "0.15 0.18 0.35 1.0", ctx);
    base->call("ImageSurface.DrawRect", "20 20 120 80 0.9 0.75 0.15 1.0", ctx);
    std::cout << "Base layer RID:" << base->getRID() << " (320x240)\n";

    overlay->call("ImageSurface.Create", "160 120", ctx);
    overlay->call("ImageSurface.Clear", "0.0 0.0 0.0 0.0", ctx);          // fully transparent
    overlay->call("ImageSurface.DrawRect", "0 0 160 60 0.2 0.85 0.4 0.6", ctx);  // half-height, 60% alpha
    std::cout << "Overlay layer RID:" << overlay->getRID() << " (160x120)\n";

    // CPU composite: overlay onto base, at (140, 130), 80% opacity. This is
    // the layer-onto-layer half of the pair -- no GPU involved at all.
    const std::string cpuBlit = std::to_string(overlay->getRID()) + " 140 130 0 0 0.8";
    base->call("ImageSurface.Blit", cpuBlit.c_str(), ctx);
    std::cout << "CPU composite: overlay -> base (" << cpuBlit << ")\n";

    // --- read the composite back, over the pixel stream -------------------
    // base.ProducePixels -> probe.ConsumePixels. A loader reaches a module
    // through its verbs and has no stream function of its own, so the reading
    // end is a probe type (ProbeProvider): the layer's picture crosses on the
    // stream, and the probe says what arrived, by verb. Checking three known
    // pixels turns "it did not crash" into "the raster is correct", and the
    // expected values are derived from the layer's own documented source-over
    // arithmetic rather than from a previous run.
    {
        ETCS::Entity* probe = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
        if (!probe)
        {
            std::cerr << "FAIL: could not load ProbeProvider:PixelProbe\n";
            return 1;
        }

        // Returns when the layer's one frame has crossed and the edge has closed.
        probe->call(base, ETCS::Buffer("ImageSurface.ProducePixels"),
                    ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);

        const std::string node = std::to_string(base->getRID());

        ETCS::Buffer size(node.c_str());
        probe->call("PixelProbe.Size", size, ctx);
        if (size.toString() != "320 240")
        {
            std::cerr << "FAIL: the base layer's picture did not arrive whole (the probe holds "
                      << size.toString() << ", expected 320 240)\n";
            return 1;
        }

        auto check = [&](const char* what, uint32_t x, uint32_t y,
                          int r, int g, int b, int a) -> bool
        {
            ETCS::Buffer io((node + " " + std::to_string(x) + " " + std::to_string(y)).c_str());
            probe->call("PixelProbe.At", io, ctx);
            const std::string got  = io.toString();
            const std::string want = std::to_string(r) + " " + std::to_string(g) + " "
                                   + std::to_string(b) + " " + std::to_string(a);
            const bool ok = (got == want);
            std::cout << (ok ? "  ok   " : "  FAIL ") << what << " (" << x << "," << y << ") = " << got;
            if (!ok) std::cout << "  expected " << want;
            std::cout << "\n";
            return ok;
        };

        std::cout << "Pixel stream readback of the base layer (" << size.toString() << "):\n";

        bool allOk = true;
        // Cleared background: ClearTo REPLACES, so exactly the clear colour.
        allOk &= check("cleared background", 200, 20, 38, 46, 89, 255);
        // Opaque DrawRect over it: alpha 1.0 takes the fast path, exact source.
        allOk &= check("opaque rect",         60, 50, 230, 191, 38, 255);
        // Composited overlay: overlay (51,217,102,153) at 0.8 opacity ->
        // effective alpha 122, source-over onto the (38,46,89,255) background.
        allOk &= check("composited overlay", 140, 130, 44, 127, 95, 255);

        probe->call("PixelProbe.Delete", "", ctx);

        if (!allOk)
        {
            std::cerr << "FAIL: CPU composite produced unexpected pixels\n";
            return 1;
        }
        std::cout << "Pixel stream readback OK -- CPU raster and compositing verified.\n";
    }

    // --- a still view is asked to change ----------------------------------
    // Nothing here moves by itself, so a camera draws again only because
    // something said its picture is old: first the scene it looks at, then the
    // camera's own background. Each is one pixel that has to come out different.
    {
        ETCS::Entity* probe  = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
        ETCS::Entity* world  = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* eye    = ETCS::spawn_entity("RenderProvider", "Camera3D", env, loader);
        ETCS::Entity* target = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        if (!probe || !world || !eye || !target)
        {
            std::cerr << "FAIL: could not spawn a camera and a scene\n";
            return 1;
        }
        world->call("Scene3D.Create", "2.0 2.0 2.0", ctx);
        world->call("Scene3D.SetColor", "0.9 0.1 0.1 1.0", ctx);
        eye->call("Camera3D.Create", "64 64", ctx);
        eye->call("Camera3D.SetBackground", "0.0 0.0 1.0 1.0", ctx);
        eye->call("Camera3D.LookAt", "0.0 0.0 -6.0 0.0 0.0 0.0", ctx);
        eye->call("Camera3D.SetLens", "60.0 0.1 100.0", ctx);
        eye->call("Camera3D.SetScene", std::to_string(world->getRID()).c_str(), ctx);
        target->call("ImageSurface.Create", "64 64", ctx);

        const std::string into = std::to_string(target->getRID());
        auto drawn = [&](const char* at) -> std::string
        {
            eye->call("Camera3D.Draw", into.c_str(), ctx);
            probe->call(target, ETCS::Buffer("ImageSurface.ProducePixels"),
                        ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
            ETCS::Buffer io((into + " " + at).c_str());
            probe->call("PixelProbe.At", io, ctx);
            return io.toString();
        };
        // Drawn until it is still, so that what follows is the only news.
        for (int i = 0; i < 3; ++i) (void)drawn("32 32");
        const std::string box = drawn("32 32"), sky = drawn("2 2");
        world->call("Scene3D.SetColor", "0.1 0.9 0.1 1.0", ctx);
        const std::string box2 = drawn("32 32");
        eye->call("Camera3D.SetBackground", "1.0 1.0 0.0 1.0", ctx);
        const std::string sky2 = drawn("2 2");

        const bool ok = box != sky && box != box2 && sky2 == "255 255 0 255";
        std::cout << (ok ? "  ok   " : "  FAIL ") << "a still view draws a change: box " << box
                  << " -> " << box2 << ", behind it " << sky << " -> " << sky2 << "\n";
        target->call("ImageSurface.Delete", "", ctx);
        eye->call("Camera3D.Delete", "", ctx);
        world->call("Scene3D.Delete", "", ctx);
        probe->call("PixelProbe.Delete", "", ctx);
        if (!ok) return 1;
    }

    // --- level surfaces, the higher order seen ----------------------------
    // A floor's edge and the wall under it, on one plane, seen over another
    // floor that runs on under the eye. From eyes that move a little, every
    // pixel of the part they share is the one of the higher order.
    {
        ETCS::Entity* probe  = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
        ETCS::Entity* world  = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* eye    = ETCS::spawn_entity("RenderProvider", "Camera3D", env, loader);
        ETCS::Entity* target = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        ETCS::Entity* floor  = world ? ETCS::make_typed_child("RenderProvider", "Scene3D", world, loader) : nullptr;
        ETCS::Entity* wall   = world ? ETCS::make_typed_child("RenderProvider", "Scene3D", world, loader) : nullptr;
        if (!probe || !eye || !target || !floor || !wall)
        {
            std::cerr << "FAIL: could not spawn a floor and a wall\n";
            return 1;
        }
        world->call("Scene3D.Create", "100.0 0.5 100.0", ctx);
        world->call("Scene3D.SetPosition", "0.0 -2.75 0.0", ctx);
        world->call("Scene3D.SetColor", "0.2 0.2 0.9 1.0", ctx);
        floor->call("Scene3D.Create", "100.0 0.5 49.0", ctx);        // its top at 0, its edge at z 51
        floor->call("Scene3D.SetPosition", "0.0 2.5 75.5", ctx);
        floor->call("Scene3D.SetColor", "0.9 0.1 0.1 1.0", ctx);
        wall->call("Scene3D.Create", "100.0 2.5 0.3", ctx);          // its face at z 51 too, up into the floor's edge
        wall->call("Scene3D.SetPosition", "0.0 1.49 51.15", ctx);
        wall->call("Scene3D.SetColor", "0.1 0.9 0.1 1.0", ctx);
        eye->call("Camera3D.Create", "160 90", ctx);
        eye->call("Camera3D.SetLens", "60.0 0.05 400.0", ctx);
        eye->call("Camera3D.SetScene", std::to_string(world->getRID()).c_str(), ctx);
        target->call("ImageSurface.Create", "160 90", ctx);
        const std::string into = std::to_string(target->getRID());
        // Over ten eyes, how many of the pixels on the shared strip are red, how many green.
        auto seen = [&](int& red, int& green)
        {
            red = green = 0;
            for (int i = 0; i < 10; ++i)
            {
                char at[96];
                const double x = 3.0 + 0.013 * i, z = 46.0 + 0.007 * i;
                std::snprintf(at, sizeof at, "%.3f 0.400 %.3f %.3f -0.250 51.0", x, z, x + 1.5);
                eye->call("Camera3D.LookAt", at, ctx);
                eye->call("Camera3D.Draw", into.c_str(), ctx);
                probe->call(target, ETCS::Buffer("ImageSurface.ProducePixels"),
                            ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
                for (int px = 40; px < 120; px += 2)
                    for (int py = 44; py < 47; ++py)
                    {
                        ETCS::Buffer io((into + " " + std::to_string(px) + " " + std::to_string(py)).c_str());
                        probe->call("PixelProbe.At", io, ctx);
                        int r = 0, g = 0, b = 0;
                        std::sscanf(io.c_str(), "%d %d %d", &r, &g, &b);
                        red += r > g && r > b; green += g > r && g > b;
                    }
            }
        };
        int red[2], green[2];
        wall->call("Scene3D.SetOrder", "1", ctx);
        seen(red[0], green[0]);
        floor->call("Scene3D.SetOrder", "2", ctx);
        seen(red[1], green[1]);
        const bool ok = red[0] == 0 && green[0] == 1200 && red[1] == 1200 && green[1] == 0;
        std::cout << (ok ? "  ok   " : "  FAIL ") << "two level surfaces, the higher order seen at every pixel: the wall over the floor's edge "
                  << green[0] << " of 1200, and the floor's edge over the wall " << red[1] << "\n";
        target->call("ImageSurface.Delete", "", ctx);
        eye->call("Camera3D.Delete", "", ctx);
        world->call("Scene3D.Delete", "", ctx);
        probe->call("PixelProbe.Delete", "", ctx);
        if (!ok) return 1;
    }

    // --- parts of one thing, and the material they share ------------------
    // A body never drawn, turned a quarter, with three parts held in its frame:
    // each is drawn where the body's turn takes it, in its material's colour,
    // and those alike in mesh and material stand next to each other.
    {
        ETCS::Entity* probe  = ETCS::spawn_entity("ProbeProvider", "PixelProbe", env, loader);
        ETCS::Entity* world  = ETCS::spawn_entity("RenderProvider", "Scene3D", env, loader);
        ETCS::Entity* eye    = ETCS::spawn_entity("RenderProvider", "Camera3D", env, loader);
        ETCS::Entity* target = ETCS::spawn_entity("RenderProvider", "ImageSurface", env, loader);
        ETCS::Entity* body   = world ? ETCS::make_typed_child("RenderProvider", "Scene3D", world, loader) : nullptr;
        ETCS::Entity* paint  = world ? ETCS::make_typed_child("RenderProvider", "Material", world, loader) : nullptr;
        ETCS::Entity* ball   = world ? ETCS::make_typed_child("RenderProvider", "Mesh", world, loader) : nullptr;
        ETCS::Entity* part[3] = {};
        for (ETCS::Entity*& p : part) p = body ? ETCS::make_typed_child("RenderProvider", "Scene3D", body, loader) : nullptr;
        if (!probe || !eye || !target || !paint || !ball || !part[0] || !part[1] || !part[2])
        {
            std::cerr << "FAIL: could not spawn a body and its parts\n";
            return 1;
        }
        world->call("Scene3D.Create", "1.0 1.0 1.0", ctx);
        world->call("Scene3D.SetVisible", "0", ctx);
        body->call("Scene3D.Create", "1.0 1.0 1.0", ctx);
        body->call("Scene3D.SetVisible", "0", ctx);
        body->call("Scene3D.Pose", "1.0 0.0 0.0 0.0 0.70710678 0.0 0.70710678", ctx);   // its +z to the world's +x
        paint->call("Material.Create", "0.1 0.9 0.1 1.0", ctx);
        ball->call("Mesh.Create", "", ctx);
        ball->call("Mesh.Sphere", "16", ctx);
        const char* at[3] = { "0.0 0.0 3.0", "0.0 0.0 -3.0", "2.0 0.0 0.0" };           // to (4, 0), (-2, 0) and (1, -2)
        for (int i = 0; i < 3; ++i)
        {
            part[i]->call("Scene3D.Create", "1.0 1.0 1.0", ctx);
            part[i]->call("Scene3D.SetPosition", at[i], ctx);
            part[i]->call("Scene3D.SetColor", "0.9 0.1 0.1 1.0", ctx);
        }
        for (int i : { 0, 2 })   // the first and the last alike, the one between them not
        {
            part[i]->call("Scene3D.SetMesh", std::to_string(ball->getRID()).c_str(), ctx);
            part[i]->call("Scene3D.SetMaterial", std::to_string(paint->getRID()).c_str(), ctx);
        }
        eye->call("Camera3D.Create", "120 120", ctx);
        eye->call("Camera3D.SetLens", "60.0 0.1 100.0", ctx);
        eye->call("Camera3D.LookAt", "0.0 12.0 -0.01 0.0 0.0 0.0", ctx);                 // from straight over, +z up the picture
        eye->call("Camera3D.SetScene", std::to_string(world->getRID()).c_str(), ctx);
        target->call("ImageSurface.Create", "120 120", ctx);
        const std::string into = std::to_string(target->getRID());
        // What is seen at a place on the ground: r, g, b for one plain colour, else -.
        auto seen = [&](double x, double z)
        {
            const double scale = 60.0 / 0.57735 / 11.5;
            ETCS::Buffer io((into + " " + std::to_string(static_cast<int>(60.5 + x * scale)) + " " + std::to_string(static_cast<int>(60.5 - z * scale))).c_str());
            probe->call("PixelProbe.At", io, ctx);
            int r = 0, g = 0, b = 0;
            std::sscanf(io.c_str(), "%d %d %d", &r, &g, &b);
            return r > 100 && g < 60 && b < 60 ? 'r' : g > 100 && r < 60 && b < 60 ? 'g' : b > 100 && r < 60 && g < 60 ? 'b' : '-';
        };
        auto look = [&]()
        {
            eye->call("Camera3D.Draw", into.c_str(), ctx);
            probe->call(target, ETCS::Buffer("ImageSurface.ProducePixels"),
                        ETCS::Buffer("PixelProbe.ConsumePixels"), ETCS::Buffer(""), ctx);
            return std::string{ seen(4.0, 0.0), seen(-2.0, 0.0), seen(1.0, -2.0), seen(1.0, 0.0) };
        };
        const std::string made = look();
        paint->call("Material.SetColor", "0.1 0.1 0.9 1.0", ctx);
        const std::string painted = look();
        std::vector<std::pair<ETCS::Buffer, ETCS::RID>> kids;
        body->getOrderedTypedChildren(kids);
        const bool beside = kids.size() == 3 && kids[1].second != part[1]->getRID();
        part[0]->call("Scene3D.SetMaterial", "0", ctx);
        const std::string own = look();
        const bool ok = made == "grg-" && painted == "brb-" && own == "rrb-" && beside;
        std::cout << (ok ? "  ok   " : "  FAIL ") << "a body's parts drawn where its turn takes them, in their material's colour: " << made << ", painted again " << painted
                  << ", one out of it " << own << (beside ? ", those alike side by side" : ", those alike apart") << "\n";
        target->call("ImageSurface.Delete", "", ctx);
        eye->call("Camera3D.Delete", "", ctx);
        world->call("Scene3D.Delete", "", ctx);
        probe->call("PixelProbe.Delete", "", ctx);
        if (!ok) return 1;
    }

    // --- one explicit frame ----------------------------------------------
    // Proves Clear/DrawRect/Blit work as individually addressable calls in
    // call order, which is the surface a script (and later PintaProvider)
    // actually uses. GPU composite: the finished base layer onto the window
    // surface, scaled to 640x480, then a rect ON TOP of it -- if ordering
    // were not preserved the rect would disappear under the blit.
    surface->call("Surface.Clear", "0.05 0.05 0.08 1.0", ctx);
    const std::string gpuBlit = std::to_string(base->getRID()) + " 80 60 640 480 1.0";
    surface->call("Surface.Blit", gpuBlit.c_str(), ctx);
    surface->call("Surface.DrawRect", "40 40 80 40 0.85 0.2 0.2 1.0", ctx);
    surface->call("Surface.Present", "", ctx);
    std::cout << "First frame presented (GPU composite: " << gpuBlit << ")\n";

    surface->call("Surface.RunDemo", std::to_string(frames).c_str(), ctx);
    std::cout << "RunDemo(" << frames << ") complete.\n";

    overlay->call("ImageSurface.Delete", "", ctx);
    base->call("ImageSurface.Delete", "", ctx);
    surface->call("Surface.Delete", "", ctx);
    instance->call("Instance.Delete", "", ctx);
    window->call("Window.Delete", "", ctx);
    ETCS::PendingUnloadRegistry::getInstance().join_all();

    std::cout << "RenderProvider test complete.\n";
    return 0;
}
