// Operates the restyled launcher without a window, on the data folder in DW8_DATA_DIR only.
int ClickTest() {
    if (!_wgetenv(L"DW8_DATA_DIR")) return 99;  // never on the real settings
    const int w = 1280, h = 860;
    CreateDevice(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc); wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"DW8LookTest";
    RegisterClassExW(&wc);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"t", WS_POPUP, 0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    ImGui::CreateContext(); SetupStyle();
    ImGui_ImplWin32_Init(g.hwnd); ImGui_ImplDX11_Init(g_device, g_context);
    D3D11_TEXTURE2D_DESC td{}; td.Width = w; td.Height = h; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* target; ID3D11RenderTargetView* rtv;
    g_device->CreateTexture2D(&td, nullptr, &target); g_device->CreateRenderTargetView(target, nullptr, &rtv);
    FILE* out = _wfopen((g.paths.data / L"result.txt").c_str(), L"w");
    int bad = 0;
    ImVec2 mouse(700, 60);
    auto frame = [&](int n = 1) {
        while (n--) {
            ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame();
            ImGui::GetIO().DisplaySize = ImVec2(w, h); ImGui::GetIO().DeltaTime = 0.02f;
            ImGui::GetIO().AddMousePosEvent(mouse.x, mouse.y);
            ImGui::NewFrame(); g_spots.clear(); Frame(); ImGui::Render();
            const float c[4] = {0, 0, 0, 1};
            g_context->OMSetRenderTargets(1, &rtv, nullptr); g_context->ClearRenderTargetView(rtv, c);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
    };
    auto shot = [&](const char* name) { SavePng(target, w, h, g.paths.data / (std::string(name) + ".png")); };
    auto check = [&](bool ok, const std::string& what) { std::fprintf(out, "%s %s\n", ok ? "ok  " : "FAIL", what.c_str()); std::fflush(out); bad += !ok; };
    // Scrolls until the control is in view, then presses at `at` (0..1) across it.
    auto click = [&](const std::string& name, float at = 0.5f, bool press = true) {
        const float low = g.page == PageSettings ? 725.0f : 845.0f, high = g.page == PageSettings ? 150.0f : 45.0f;
        frame(2);
        const bool fixed = name.rfind("page:", 0) == 0 || name.find('#', 2) != std::string::npos || name == "Cancel" || name == "Reset";
        for (int k = 0; k < 400 && !fixed; ++k) {  // cards out of view are not laid out: down, then up, until it is there
            const bool there = g_spots.count(name);
            const ImRect r = there ? g_spots[name] : ImRect();
            if (there && r.Min.y > high && r.Max.y < low) break;
            mouse = ImVec2(g.page == PageSettings ? 700 : 1262, 450);
            ImGui::GetIO().AddMouseWheelEvent(0, there ? (r.Max.y >= low ? -0.5f : 0.5f) : k < 130 ? -1.0f : 1.0f);
            frame(2);
        }
        if (!g_spots.count(name)) { check(false, "no control " + name); return; }
        const ImRect r = g_spots[name];
        mouse = ImVec2(r.Min.x + r.GetWidth() * at, r.GetCenter().y);
        frame(3);
        if (!press) return;
        ImGui::GetIO().AddMouseButtonEvent(0, true); frame(2);
        ImGui::GetIO().AddMouseButtonEvent(0, false); frame(3);
    };
    auto ini = [&](const char* key) { IniFile f; f.Load(g.paths.Ini()); return f.Get(key, "?"); };
    auto page = [&](int p) { click(std::string("page:") + kPageNames[p]); check(g.page == p, std::string("page ") + kPageNames[p]); };
    frame(6);
    page(PageSettings);
    std::string v = ini("fullscreen"); click("##fullscreen"); check(ini("fullscreen") != v, "check box: fullscreen " + v + " -> " + ini("fullscreen"));
    SetGame("frame_rate", "120"); click("##frame_rate<"); check(ini("frame_rate") == "90", "left arrow: 120 -> " + ini("frame_rate"));
    click("##frame_rate>"); check(ini("frame_rate") == "120", "right arrow: 90 -> " + ini("frame_rate"));
    click("##frame_rate="); shot("list"); click("##frame_rate#0"); check(ini("frame_rate") == "30", "list: -> " + ini("frame_rate"));
    click("##frame_rate<"); check(ini("frame_rate") == "30", "left arrow at the first choice does nothing");
    v = ini("hud_layout"); SetGame("output_res", "3840x2160"); click("##hud_layout>"); check(ini("hud_layout") == v, "greyed-out row does nothing: hud_layout " + ini("hud_layout"));
    click("##vsync", 0.5f, false); check(Look::rows.box_label == "V-Sync" && !Look::rows.box_help.empty(), "help follows the mouse: " + Look::rows.box_label);
    shot("hover");
    click("##dof", 0.0f); check(ini("dof_strength") == "0", "slider to its start: dof " + ini("dof_strength"));
    click("##dof", 0.99f); check(ini("dof_strength") == "100", "slider to its end: dof " + ini("dof_strength"));
    click("##fov", 0.5f); check(std::atoi(ini("fov").c_str()) == 110, "slider middle: fov " + ini("fov"));
    SetGame("anti_aliasing", "dlaa"); click("##sharp", 0.5f); check(ini("dlss_sharpness") == "0.50" || ini("sharpness") == "0.50", "sharpness (DLSS): " + ini("dlss_sharpness") + " / FSR " + ini("sharpness"));
    shot("sharp");
    v = ini("sharpness"); SetGame("anti_aliasing", "fsr3"); click("##sharp", 0.25f); check(ini("sharpness") == "0.25" && ini("sharpen") == "1", "sharpness (FSR): " + ini("sharpness"));
    SetGame("anti_aliasing", "taa"); click("##sharp", 0.9f); check(ini("sharpness") == "0.25", "sharpness is off with TAA");
    click("##stats"); const bool stats = g.ls.frame_stats; click("##stats"); check(stats != g.ls.frame_stats, "launch option toggles");
    page(PageControllers);
    std::string pad = g_input.pad[1]; click("##pad" + std::string(kActions[1].name) + ">"); check(g_input.pad[1] != pad, "controller button: " + pad + " -> " + g_input.pad[1]);
    v = std::to_string(g_input.pad_invert); click("##padinv"); check(v != std::to_string(g_input.pad_invert), "invert camera");
    click("##button_icons="); check(g_spots.count("##button_icons#4"), "list opens in a card"); shot("list2"); click("##button_icons#4"); check(ini("button_icons") == "playstation5", "button icons: " + ini("button_icons"));
    page(PageKeyboard);
    v = std::to_string(g_input.mouse_look); click("##look"); check(v != std::to_string(g_input.mouse_look), "mouse look");
    click("##sens", 0.5f); { InputConfig c; c.Load(g.paths.InputIni()); check(c.sensitivity > 2.3f && c.sensitivity < 2.8f, "mouse sensitivity saved: " + std::to_string(c.sensitivity)); }
    click("Reset keyboard and mouse to the defaults"); check(g.confirm_reset_keys, "reset asks first"); shot("dialog"); click("Reset"); check(!g.confirm_reset_keys, "reset closes");
    g.capture_action = 4; frame(3); shot("capture"); g.capture_action = -1; frame(3);
    page(PageMods);
    v = std::to_string(g.mods.enabled); click("##mods_on"); check(v != std::to_string(g.mods.enabled), "mods switch"); if (!g.mods.enabled) click("##mods_on");
    const std::string aff = g.ls.weapon_affinity; click("##affinity="); click("##affinity#0"); check(g.ls.weapon_affinity == "normal", "affinity: " + aff + " -> " + g.ls.weapon_affinity);
    if (!g.mods.mods.empty()) { const bool on = g.mods.mods.back().enabled; click("##on"); check(on != g.mods.mods.back().enabled, "one mod on/off"); }
    page(PageSaves); frame(60);
    const size_t n = g.backups.size(); click("Back up now"); frame(5); g.saves_scanned = -100; frame(5); check(g.backups.size() == n + 1, "back up now: " + std::to_string(g.backups.size()) + " (test folder)");
    click("Restore"); check(g.confirm_restore >= 0, "restore asks first"); shot("restore"); click("Cancel"); check(g.confirm_restore < 0, "Cancel closes it");
    page(PageAchievements);
    if (g_spots.count("Locked")) { click("Locked"); check(g.achievement_filter == 2, "achievement filter"); }
    page(PagePlay);
    const bool close = g.ls.close_on_play; click("##close_on_play"); check(close != g.ls.close_on_play, "close on play");
    mouse = g_spots.count("now0") ? g_spots["now0"].GetCenter() : ImVec2(); frame(3); ImGui::GetIO().AddMouseButtonEvent(0, true); frame(2); ImGui::GetIO().AddMouseButtonEvent(0, false); frame(3);
    shot("after_cell");
    check(g.page == PageSettings, "settings cell opened page " + std::to_string(g.page));
    g.scale = 1.5f; SetupStyle(); frame(4); check(true, "moving to another screen scale does not crash"); shot("rescaled");
    std::fprintf(out, "%d failed\n", bad); std::fclose(out);
    return bad;
}
