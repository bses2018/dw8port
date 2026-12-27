// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: the HDR rows of the DISPLAY tab (included by ucport_overlay.cpp inside its namespace,
// after Row / Toggle / Choice). Kept here so the menu file itself only gains the call.

/// A Choice row over a list of values (nits, percent) stored as the value itself.
Row HdrValueRow(const char* label, const std::vector<int>& values, std::vector<std::string> names,
                std::atomic<int>& value, const char* help) {
    const auto nearest = [values](int current) {
        int best = 0;
        for (int i = 1; i < int(values.size()); ++i) {
            if (std::abs(values[i] - current) < std::abs(values[best] - current)) {
                best = i;
            }
        }
        return best;
    };
    return Choice(label, std::move(names), value, help,
                  [values](int index) { return values[index]; }, nearest);
}

void AddHdrRows(std::vector<Row>& rows) {
    auto& s = UcSettings::Get();
    Row hdr = Toggle("HDR", s.hdr,
                     "HDR10 output for HDR displays (turn on HDR in Windows first). The picture "
                     "keeps the game's own look: HUD, menus and everything up to bright white "
                     "are shown as before at the paper white level below, and only the "
                     "highlights the original had to clip (fire, sun, sky, effects) go brighter, "
                     "up to the display's peak. Applied after a restart.");
    if (s.hdr != s.startup_hdr) {
        hdr.badge = "RESTART";
    } else if (s.startup_hdr && !UcHdr::Active()) {
        hdr.badge = "WINDOWS HDR IS OFF";
    }
    rows.push_back(std::move(hdr));
    if (!UcHdr::Active()) {
        return;
    }
    {
        const int display = int(UcHdr::DisplayPeakNits() + 0.5f);
        const std::string automatic =
            display > 0 ? "Auto (display: " + std::to_string(display) + " nits)" : "Auto (1000 nits)";
        rows.push_back(HdrValueRow(
            "HDR peak brightness", {0, 400, 500, 600, 700, 800, 1000, 1200, 1500, 2000, 3000, 4000},
            {automatic, "400 nits", "500 nits", "600 nits", "700 nits", "800 nits", "1000 nits",
             "1200 nits", "1500 nits", "2000 nits", "3000 nits", "4000 nits"},
            s.hdr_peak,
            "The brightest level sent to the display: highlights roll off smoothly towards it. "
            "Auto uses the peak Windows reports for the display (the Windows HDR Calibration "
            "app sets it). Too high clips the brightest details, too low wastes the display. "
            "Applied live."));
    }
    rows.push_back(HdrValueRow(
        "HDR paper white", {80, 100, 120, 150, 180, 200, 220, 250, 300, 350, 400},
        {"80 nits", "100 nits", "120 nits", "150 nits", "180 nits", "200 nits", "220 nits",
         "250 nits", "300 nits", "350 nits", "400 nits"},
        s.hdr_paper_white,
        "The brightness of white in the HUD, menus and text, and of the whole picture below the "
        "highlights: the overall brightness. 200 nits suits a normally lit room; lower it for "
        "a dark room. Applied live."));
    rows.push_back(HdrValueRow(
        "HDR highlights", {0, 25, 50, 75, 100},
        {"0 % (only what the original clipped)", "25 %", "50 %", "75 %", "100 % (strongest)"},
        s.hdr_highlights,
        "How much of the bright end of the picture is extended. 0 %: everything the original "
        "shows stays exactly as it was and only parts brighter than its white get extra "
        "brightness (subtle). 50 %: the brightest eighth of the original's range is opened up "
        "too. 100 %: everything above mid-bright surfaces gets brighter. Applied live."));
    rows.push_back(Choice("HDR test view",
                          {"Off", "Split: SDR left, HDR right", "Brightness map", "Highlights only"},
                          s.hdr_view,
                          "For checking the HDR picture. Split: the left half shows the picture "
                          "without the extended highlights. Brightness map: grey up to paper "
                          "white, then blue, green, yellow, red towards the peak, magenta at the "
                          "peak. Highlights only: the added brightness alone. Not saved."));
}
