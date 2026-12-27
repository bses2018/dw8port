// The Steam save import on the Saves page. Included by dw8_launcher.cpp; the work is done by
// tools/dw8_pc_save.py (status: shows both saves; import: backs up the port's saves, then replaces the save).

struct PcSave {
    std::atomic<bool> busy{false}, checked{false}, importing{false};
    std::mutex mutex;  // the texts below
    std::string path, date, steam, port, error, message;
    bool suspended = false, failed = false;
    std::string chosen;  // a file the player picked (empty: the newest one in Documents)
    bool confirm = false;
} g_pcsave;

std::vector<std::wstring> PcSaveCommand(const wchar_t* what, const std::string& file) {
    std::vector<std::wstring> cmd = g.python.command;
    cmd.insert(cmd.end(), {(g.paths.port / L"tools" / L"dw8_pc_save.py").wstring(), what});
    if (!file.empty()) cmd.push_back(TextPath(file).wstring());
    cmd.insert(cmd.end(), {L"--user", g.paths.User().wstring()});
    return cmd;
}

bool PcSaveBusy() { return g_pcsave.busy && g_pcsave.importing; }

void PcSaveCheck() {
    if (g_pcsave.busy) return;
    g_pcsave.checked = true;
    if (!g.python.ok || g.python.command.empty()) return;
    g_pcsave.busy = true;
    std::thread([cmd = PcSaveCommand(L"status", g_pcsave.chosen)] {
        std::string path, date, steam, port, error, last, start_error;
        bool suspended = false;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(), [&](const std::string& l) {
            if (l.rfind("@save ", 0) == 0 && l.size() > 23) date = l.substr(6, 16), path = l.substr(23);
            else if (l.rfind("@steam ", 0) == 0) steam = l.substr(7);
            else if (l.rfind("@port ", 0) == 0) port = l.substr(6);
            else if (l.rfind("@error ", 0) == 0) error = l.substr(7);
            else if (l == "@suspended") suspended = true;
            else if (!l.empty()) last = l;
        }, &start_error);
        if (code != 0) error = !start_error.empty() ? start_error : !last.empty() ? last : "tools/dw8_pc_save.py did not run";
        {
            std::lock_guard<std::mutex> lock(g_pcsave.mutex);
            g_pcsave.path = path, g_pcsave.date = date, g_pcsave.steam = steam, g_pcsave.port = port;
            g_pcsave.error = error, g_pcsave.suspended = suspended;
        }
        g_pcsave.busy = false;
    }).detach();
}

void PcSaveImport(const std::string& file) {
    if (g_pcsave.busy || g.running || g.busy || g.readonly) return;
    g_pcsave.busy = true;
    g_pcsave.importing = true;
    AddLog("Saves: importing " + file);
    std::thread([cmd = PcSaveCommand(L"import", file)] {
        std::string error, last, backup, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(), [&](const std::string& l) {
            if (l.rfind("Error: ", 0) == 0) error = l.substr(7);
            else if (l.rfind("Backup of the port's saves: ", 0) == 0) backup = PathText(TextPath(l.substr(28)).filename());
            if (!l.empty()) last = l;
        }, &start_error);
        if (code != 0 && error.empty()) error = !start_error.empty() ? start_error : last;
        {
            std::lock_guard<std::mutex> lock(g_pcsave.mutex);
            g_pcsave.failed = code != 0;
            g_pcsave.message = code == 0 ? "Imported. The port's save from before is below under Backups: " + backup + "."
                                         : "Not imported: " + error;
        }
        AddLog(code == 0 ? "Saves: Steam save imported, backup " + backup : "Saves: not imported: " + error);
        g_pcsave.busy = false;
        g_pcsave.importing = false;
        g_pcsave.checked = false;  // show the port's save as it is now
    }).detach();
    g.saves_scanned = -100.0;
}

void PcSaveCard() {
    if (!g_pcsave.checked && !g_pcsave.busy && g.python.ok) PcSaveCheck();
    while (g.readonly && g_pcsave.busy) Sleep(20);  // --screenshot draws a few frames only
    std::string path, date, steam, port, error, message;
    bool suspended, failed;
    {
        std::lock_guard<std::mutex> lock(g_pcsave.mutex);
        path = g_pcsave.path, date = g_pcsave.date, steam = g_pcsave.steam, port = g_pcsave.port;
        error = g_pcsave.error, message = g_pcsave.message, suspended = g_pcsave.suspended, failed = g_pcsave.failed;
    }
    const bool idle = !g_pcsave.busy;
    if (BeginCard("pcsave", "Do you want to bring in your Steam save?")) {
        Wrapped(kMuted, "Go on in the port where you stopped on Steam: gold, officers, weapons, story and Ambition Mode. It "
                        "replaces the port's progress, the two are not mixed. The port's settings and score rankings stay. "
                        "Your Steam save is only read.");
        ImGui::Dummy(ImVec2(0, S(4)));
        if (!idle) TextColored(kMuted, "Working...");
        else if (!error.empty()) StatusLine(false, "Steam save", (path.empty() ? "" : path + ": ") + error);
        else if (!steam.empty()) StatusLine(true, "Steam save", steam);
        else StatusLine(false, "Steam save", "not found by itself: choose your save.dat", true);
        if (idle && error.empty() && !steam.empty()) {
            ImGui::Dummy(ImVec2(S(16), 0));  // under the save it belongs to
            ImGui::SameLine(0, S(9));
            TextColored(kMuted, "Saved " + date + "   " + path);
        }
        if (idle && !port.empty()) StatusLine(true, "Port save", port);
        else if (idle) StatusLine(false, "Port save", "none yet: start the game once so that it creates one, then come back", true);
        if (idle && suspended)
            Wrapped(kWarn, "A battle is suspended in the Steam save. It cannot be carried over: finish it on Steam first if you want to keep it.");
        if (Button("Choose save.dat...", idle)) {
            std::string chosen;
            if (PickFile(chosen, L"Your Steam save (Documents\\TecmoKoei\\Dynasty Warriors 8\\Savedata\\save.dat)", L"save.dat", L"*.dat")) {
                g_pcsave.chosen = chosen;
                PcSaveCheck();
            }
        }
        ImGui::SameLine();
        if (Button("Find it for me##pcsave", idle)) {
            g_pcsave.chosen.clear();
            PcSaveCheck();
        }
        ImGui::Dummy(ImVec2(0, S(4)));
        if (PrimaryButton("Import this save", ImVec2(S(240), S(42)),
                          idle && !steam.empty() && error.empty() && !port.empty() && !g.running && !g.busy))
            g_pcsave.confirm = true;
        if (g.running) TextColored(kMuted, "Close the game first.");
        if (!message.empty()) Wrapped(failed ? kBad : kOk, message);
        EndCard();
    }
    if (g_pcsave.confirm) ImGui::OpenPopup("pcsave_import");
    if (BeginDialog("pcsave_import")) {
        TextColored(kText, "Replace the port's progress with your Steam save?");
        TextColored(kMuted, "Port now:   " + port);
        TextColored(kMuted, "From Steam: " + steam);
        TextColored(kMuted, "The port's saves are backed up first; you can restore them on this page.");
        if (PrimaryButton("Import", ImVec2(S(120), 0), !g.running, 18.0f)) {
            PcSaveImport(path);  // the file shown, not whatever is newest by now
            g_pcsave.confirm = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (Button("Cancel")) {
            g_pcsave.confirm = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}
