// SPDX-License-Identifier: GPL-2.0-or-later
// The DLC page: imports the player's own Steam DLC (DW3-DW6 outfit packs, Japanese voices) into the
// port with tools/dw8_dlc.py, which does all the work and reports in "@" lines (its docstring
// lists them). Included by dw8_launcher.cpp; all of its state is here.

constexpr int kDlcVoices = 316869;
struct DlcPack {
    int id;
    const char* name;
    std::atomic<int> state{0};  // in the Steam folder: 0 not there, 1 ready, 2 incomplete
    std::atomic<int> outfits{0}, installed{0};
    bool Voices() const { return id == kDlcVoices; }
};
struct DlcState {
    // Newest first, as the game lists them.
    DlcPack packs[5] = {{316445, "DYNASTY WARRIORS 6 outfits"}, {316444, "DYNASTY WARRIORS 5 outfits"},
                        {316443, "DYNASTY WARRIORS 4 outfits"}, {316442, "DYNASTY WARRIORS 3 outfits"},
                        {kDlcVoices, "Japanese voices"}};
    std::atomic<bool> busy{false}, checking{false}, cancel{false}, checked{false};
    std::atomic<int> done{0}, total{0}, eta{-1};
    std::atomic<bool> voices{false};  // done and total are MB of voice files, not outfits
    std::atomic<std::uint64_t> need{0}, free{0};
    std::mutex mutex;  // the texts below
    std::string pc_dir, device, message, check_error;
    std::vector<std::string> notes;
    bool failed = false;
    double remove_armed = -100.0;
} g_dlc;

bool DlcImporting() { return g_dlc.busy; }

fs::path DlcCancelFile() { return g.paths.data / L"dlc-import.cancel"; }

std::vector<std::wstring> DlcCommand(const wchar_t* what) {
    std::vector<std::wstring> cmd = g.python.command;
    std::error_code ec;
    const fs::path venv = g.paths.data / L"hdtools" / L"venv" / L"Scripts" / L"python.exe";  // a developer's Python with numpy
    if (!fs::is_directory(g.paths.port / L"pylibs", ec) && fs::is_regular_file(venv, ec)) cmd = {venv.wstring()};
    cmd.insert(cmd.end(), {(g.paths.port / L"tools" / L"dw8_dlc.py").wstring(), what, L"--data", g.paths.data.wstring(),
                           L"--game", g.game_dir.wstring()});
    if (!g.ls.steam_dir.empty()) cmd.insert(cmd.end(), {L"--pc", TextPath(g.ls.steam_dir).wstring()});
    return cmd;
}

void DlcLine(const std::string& line, std::string& error, std::string& last) {
    int id = 0, n = 0;
    unsigned long long a = 0, b = 0;
    char word[16] = "";
    auto pack = [&](int want) -> DlcPack* {
        for (auto& p : g_dlc.packs)
            if (p.id == want) return &p;
        return nullptr;
    };
    if (std::sscanf(line.c_str(), "@pack %d %15s %d", &id, word, &n) == 3) {
        if (DlcPack* p = pack(id)) {
            p->state = !std::strcmp(word, "ready") ? 1 : !std::strcmp(word, "damaged") ? 2 : 0;
            p->outfits = n;
        }
    } else if (std::sscanf(line.c_str(), "@installed %d %d", &id, &n) == 2) {
        if (DlcPack* p = pack(id)) p->installed = n;
    } else if (std::sscanf(line.c_str(), "@complete %d", &id) == 1) {
        if (DlcPack* p = pack(id)) p->installed = int(p->outfits);
    } else if (std::sscanf(line.c_str(), "@disk %llu %llu", &a, &b) == 2) g_dlc.need = a, g_dlc.free = b;
    else if (std::sscanf(line.c_str(), "@outfit %d %d", &id, &n) == 2) g_dlc.voices = false, g_dlc.done = id, g_dlc.total = n;
    else if (std::sscanf(line.c_str(), "@voice %d %d", &id, &n) == 2) g_dlc.voices = true, g_dlc.done = id, g_dlc.total = n;
    else if (std::sscanf(line.c_str(), "@eta %d", &n) == 1) g_dlc.eta = n;
    else if (line.rfind("@pcgame ", 0) == 0 || line.rfind("@gpu ", 0) == 0) {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        (line[1] == 'p' ? g_dlc.pc_dir : g_dlc.device) = line.substr(line[1] == 'p' ? 8 : 5);
    } else if (line.rfind("@note ", 0) == 0) {
        AddLog("DLC: " + line.substr(6));
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        if (g_dlc.notes.size() < 8) g_dlc.notes.push_back(line.substr(6));
    } else if (line.rfind("@error ", 0) == 0) error = line.substr(7);
    else if (!line.empty() && line[0] != '@' && line[0] != '[') last = line;  // a Python error's last line
}

// What is in the Steam folder and what is in the port already.
void DlcCheck() {
    if (g_dlc.busy || g_dlc.checking) return;
    g_dlc.checked = true;
    if (!g.python.ok || g.python.command.empty()) {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        g_dlc.check_error = "Python was not found (" + g.python.shown + ").";
        return;
    }
    for (auto& p : g_dlc.packs) p.state = 0, p.outfits = 0, p.installed = 0;
    {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        g_dlc.pc_dir.clear();
        g_dlc.check_error.clear();
    }
    g_dlc.checking = true;
    std::thread([cmd = DlcCommand(L"status")] {
        std::string error, last, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(),
                                    [&](const std::string& line) { DlcLine(line, error, last); }, &start_error);
        {
            std::lock_guard<std::mutex> lock(g_dlc.mutex);
            if (code != 0)
                g_dlc.check_error = !error.empty() ? error : !start_error.empty() ? start_error
                                    : !last.empty() ? last : "tools/dw8_dlc.py did not run (exit " + std::to_string(code) + ")";
        }
        g_dlc.checking = false;
    }).detach();
}

void DlcImport(const std::wstring& packs) {
    if (g_dlc.busy || g_dlc.checking || g.readonly || g.running || g.busy) return;
    std::vector<std::wstring> cmd = DlcCommand(L"import");
    std::error_code ec;
    fs::create_directories(g.paths.data, ec);
    fs::remove(DlcCancelFile(), ec);
    cmd.insert(cmd.end(), {L"--packs", packs, L"--cancel", DlcCancelFile().wstring()});
    g_dlc.done = 0;
    g_dlc.total = 0;
    g_dlc.eta = -1;
    g_dlc.cancel = false;
    {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        g_dlc.message.clear();
        g_dlc.device.clear();
        g_dlc.notes.clear();
        g_dlc.failed = false;
    }
    g_dlc.busy = true;
    AddLog("DLC: importing from the Steam folder");
    const bool outfits = packs != std::to_wstring(kDlcVoices), voices = packs.find(std::to_wstring(kDlcVoices)) != std::wstring::npos;
    std::thread([cmd, outfits, voices] {
        std::string error, last, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(),
                                    [&](const std::string& line) { DlcLine(line, error, last); }, &start_error);
        std::error_code ec;
        fs::remove(DlcCancelFile(), ec);
        if (code != 0 && error.empty())
            error = !start_error.empty() ? start_error : !last.empty() ? last : "exit " + std::to_string(code);
        const bool cancelled = error == "cancelled";
        {
            std::lock_guard<std::mutex> lock(g_dlc.mutex);
            g_dlc.failed = code != 0 && !cancelled;
            g_dlc.message = code == 0 ? std::string("Imported.") + (outfits ? " Choose an officer in the game and look through the outfits." : "") +
                                              (voices ? " Switch the voices to Japanese in the game's sound settings." : "")
                            : cancelled ? "Stopped. What is finished is kept: Import goes on from there."
                                        : "Not finished: " + error + ".";
        }
        AddLog(code == 0 ? "DLC: imported" : "DLC: " + error);
        g_dlc.busy = false;
        g_dlc.checked = false;  // look again
    }).detach();
}

// Deletes what the import made (the packs, the manifest, unfinished work) and nothing else.
void DlcRemove() {
    if (g_dlc.busy || g_dlc.checking || g.running || g.busy || g.readonly) return;
    std::error_code ec;
    const fs::path dir = g.paths.Dlc();
    fs::remove(dir / L"dw8-dlc-set.txt", ec);
    bool ok = true;
    for (const auto& p : g_dlc.packs) {
        fs::remove_all(dir / (L"S" + std::to_wstring(p.id)), ec);
        if (ec) ok = false;
    }
    fs::remove_all(dir / L".build", ec);
    {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        g_dlc.failed = !ok;
        g_dlc.message = ok ? "Removed the imported DLC from the port. Your Steam files were not touched."
                           : "Some files could not be deleted: " + PathText(dir);
    }
    AddLog("DLC: imported packs removed");
    g_dlc.checked = false;
}

void DlcPage() {
    PageTitle("DLC", "Play with the DLC you own on Steam. It is converted on this PC from your own files.");
    if (!g_dlc.checked && !g_dlc.busy && !g_dlc.checking && g.python.ok) DlcCheck();
    while (g.readonly && g_dlc.checking) Sleep(20);  // --screenshot draws a few frames only
    std::string pc_dir, device, message, check_error;
    std::vector<std::string> notes;
    bool failed;
    {
        std::lock_guard<std::mutex> lock(g_dlc.mutex);
        pc_dir = g_dlc.pc_dir, device = g_dlc.device, message = g_dlc.message, check_error = g_dlc.check_error;
        notes = g_dlc.notes, failed = g_dlc.failed;
    }
    const bool idle = !g_dlc.busy && !g_dlc.checking;
    int ready = 0, in_port = 0, fresh = 0, fresh_outfits = 0;
    bool fresh_voices = false;
    std::wstring fresh_ids, ready_ids;
    for (const auto& p : g_dlc.packs) {
        if (p.installed) ++in_port;
        if (p.state != 1) continue;
        ++ready, ready_ids += (ready_ids.empty() ? L"" : L",") + std::to_wstring(p.id);
        if (!p.installed) ++fresh, (p.Voices() ? void(fresh_voices = true) : void(fresh_outfits += p.outfits)), fresh_ids += (fresh_ids.empty() ? L"" : L",") + std::to_wstring(p.id);
    }

    if (BeginCard("dlc_import", "Do you want to import your PC DLC?")) {
        InfoNote("For now only the DYNASTY WARRIORS 3, 4, 5 and 6 outfit packs (Old Costume Packs on Steam) and the "
                 "Japanese voices (free on Steam) are supported. Other DLC, such as weapons, stages and music, is not imported.");
        ImGui::Dummy(ImVec2(0, S(4)));
        Wrapped(kGold, "1.  Choose the folder where Steam installed DYNASTY WARRIORS 8: Xtreme Legends Complete Edition.");
        const std::string shown = !pc_dir.empty() ? pc_dir : g.ls.steam_dir;
        if (g_dlc.checking) TextColored(kMuted, "Looking...");
        else if (!check_error.empty()) StatusLine(false, "Steam folder", (shown.empty() ? "" : shown + ": ") + check_error);
        else if (!pc_dir.empty()) StatusLine(true, "Steam folder", pc_dir + (g.ls.steam_dir.empty() ? "  (found)" : ""));
        else StatusLine(false, "Steam folder", "not found by itself: choose it", true);
        if (Button("Browse...##steam", idle)) {
            std::string chosen;
            if (PickFolder(chosen, L"The Steam folder of DYNASTY WARRIORS 8 (steamapps\\common\\Dynasty Warriors 8)")) {
                g.ls.steam_dir = chosen;
                SaveLauncher();
                DlcCheck();
            }
        }
        ImGui::SameLine();
        if (Button("Find it for me", idle)) {
            g.ls.steam_dir.clear();
            SaveLauncher();
            DlcCheck();
        }
        ImGui::SameLine();
        if (Button("Check again", idle)) DlcCheck();

        ImGui::Dummy(ImVec2(0, S(8)));
        Wrapped(kGold, "2.  Your DLC");
        for (const auto& p : g_dlc.packs) {
            const std::string count = p.Voices() ? "" : std::to_string(int(p.installed ? p.installed : p.outfits)) + " outfits, ";
            if (p.installed) StatusLine(true, p.name, count + "in the port");
            else if (p.state == 1) StatusLine(true, p.name, count + "found on Steam, not imported yet", true);
            else if (p.state == 2) StatusLine(false, p.name, "incomplete: let Steam verify the game files");
            else StatusLine(false, p.name, "not in the Steam folder", true);
        }

        ImGui::Dummy(ImVec2(0, S(8)));
        if (g_dlc.busy) {
            const int done = g_dlc.done, total = g_dlc.total, eta = g_dlc.eta;
            const std::string count = g_dlc.voices ? "Japanese voices: " + std::to_string(total ? int(done * 100ll / total) : 0) + " %"
                                                   : std::to_string(done) + " / " + std::to_string(total) + " outfits";
            ImGui::ProgressBar(total ? float(done) / float(total) : 0.0f, ImVec2(ImGui::GetContentRegionAvail().x - S(24), S(20)), count.c_str());
            std::string line = eta < 0 ? "Starting..." : eta < 90 ? "About a minute left" : "About " + std::to_string((eta + 30) / 60) + " minutes left";
            if (!device.empty() && !g_dlc.voices) line += "   On: " + device;
            Wrapped(kMuted, line);
            if (Button(g_dlc.cancel ? "Stopping..." : "Cancel", !g_dlc.cancel)) {
                g_dlc.cancel = true;
                WriteFileAtomic(DlcCancelFile(), "cancel");  // tools/dw8_dlc.py --cancel
            }
            ImGui::SameLine();
            TextColored(kMuted, "You can stop at any time and go on later.");
        } else {
            Wrapped(kGold, "3.  Import");
            const bool again = !fresh && ready;
            const bool space = again || g_dlc.free > g_dlc.need + 200000000ull;
            const std::string label = fresh ? "Import " + (fresh_outfits ? std::to_string(fresh_outfits) + " outfits" + (fresh_voices ? " and voices" : "")
                                                                        : std::string("Japanese voices"))
                                      : again ? "Import all again" : "Import";
            const auto press = [&](bool on) { return again ? Button(label.c_str(), on) : PrimaryButton(label.c_str(), ImVec2(S(280), S(42)), on); };
            if (press(ready && space && idle && g.game.ok && !g.running && !g.busy))
                DlcImport(fresh ? fresh_ids : ready_ids);
            if (g.running) TextColored(kMuted, "Close the game first.");
            else if (!g.game.ok) TextColored(kBad, "Choose the PS4 game folder on the Game folder page first.");
            else if (ready && !space)
                Wrapped(kBad, "Not enough free space: " + FormatBytes(g_dlc.need) + " needed, " + FormatBytes(g_dlc.free) + " free.");
            else if (fresh)
                Wrapped(kMuted, "Takes " + FormatBytes(g_dlc.need) + ". A fast PC needs about " +
                                    (!fresh_outfits ? "5" : fresh_voices ? "25" : "20") + " minutes, a slow one can take "
                                "much longer. You can keep using the PC, but not play meanwhile.");
            else if (!ready && idle && !pc_dir.empty() && !in_port)
                Wrapped(kMuted, "None of these is in this folder. Install them in Steam, then press Check again.");
        }
        if (!message.empty()) Wrapped(failed ? kBad : kOk, message);
        for (const auto& n : notes) Wrapped(kWarn, n);
        EndCard();
    }

    if (in_port && BeginCard("dlc_port", "In the port")) {
        if (Toggle("##dlc_on", &g.ls.dlc, idle)) SaveLauncher();
        ImGui::SameLine();
        TextColored(g.ls.dlc ? kText : kMuted, g.ls.dlc ? "DLC on: in the game from its next start" : "DLC off (the game as it is)");
        for (const auto& p : g_dlc.packs)
            if (p.Voices() && p.installed) Wrapped(kMuted, "Voices: switch between English and Japanese in the game's sound settings. The Japanese cutscene movies are in the PS4 game already.");
        const bool confirm = ImGui::GetTime() - g_dlc.remove_armed < 5.0;
        if (Button(confirm ? "Click again to remove them" : "Remove from the port", idle && !g.running && !g.busy)) {
            if (confirm) DlcRemove();
            g_dlc.remove_armed = confirm ? -100.0 : ImGui::GetTime();
        }
        EndCard();
    }
}
