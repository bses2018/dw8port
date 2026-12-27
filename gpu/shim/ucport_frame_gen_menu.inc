// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: the frame generation row of the DISPLAY tab (included by ucport_overlay.cpp inside its
// namespace, after Row / Choice). Kept here so the menu file itself only gains the call.

void AddFrameGenRows(std::vector<Row>& rows) {
    auto& s = UcSettings::Get();
    std::vector<std::string> options = {"Off", "FSR 3.1"};
    if (s.dlssg_max_multiplier > 1) { // DLSS Frame Generation can run (RTX 40 or newer)
        options.push_back("DLSS");
    }
    Row row = Choice("Frame generation", std::move(options), s.frame_gen,
                     "Shows one generated picture between every two of the game's: 30 FPS looks "
                     "like 60, 60 like 120. The game itself runs as before at the frame rate "
                     "above, so set that to half your display's refresh rate (30 on a 60 Hz "
                     "display, 60 on 120 Hz). For PCs that cannot hold 60: choose 30 FPS and turn "
                     "this on. FSR 3.1 works on every graphics card. Adds about half a frame "
                     "of input delay; menus and movies are not generated. Applied live.");
    const bool on = s.frame_gen != UcSettings::FrameGenOff;
    const unsigned selected = UcFrameGen::SelectedGameHz();
    const unsigned display = UcFrameGen::DisplayHz();
    if (UcFrameGen::RateProblem(selected)) {
        // The display cannot show two pictures per game frame at this frame rate: name the highest
        // frame rate that works here (half the display's refresh rate).
        int best = 0;
        for (int r = 0; r < UcSettings::FrameRateCount; ++r) {
            const int fps = UcSettings::FrameRates[r];
            const unsigned game = unsigned(s.vrr && fps > 30 ? fps - UcSettings::VrrMargin : fps);
            if (fps > best && !UcFrameGen::RateProblem(game)) {
                best = fps;
            }
        }
        const unsigned shown = (display + 1) % 60 == 0 || display == 143 ? display + 1 : display; // 119.88 Hz
        const std::string rate = best ? std::to_string(best) : std::to_string(display / 2);
        row.badge = "Set Frame rate to " + rate + " or lower first";
        row.help = "Frame generation shows one extra picture per game frame, so the game may run at "
                   "half your display's refresh rate at most. This display runs at " +
                   std::to_string(shown) + " Hz: set Frame rate above to " + rate +
                   " FPS or lower, then turn this on. FSR 3.1 works on every graphics card, DLSS "
                   "needs a GeForce RTX 40 or newer.";
        row.enabled = on; // it can still be turned off
    } else if (on && UcFrameGen::RateProblem(UcFrameGen::SessionGameHz())) {
        row.badge = "Starts after a restart"; // the lower frame rate is not applied yet
    } else if (on && s.frame_gen_problem.load()) {
        row.badge = "Not available";
        row.help = std::string("Frame generation could not start: ") + s.frame_gen_problem.load() +
                   ". Choose Off, then FSR 3.1 to try again.";
    }
    rows.push_back(std::move(row));
}
