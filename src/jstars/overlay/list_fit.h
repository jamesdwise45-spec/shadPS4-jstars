// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// list_fit.h -- fits a page's row list between its top and the help line (hub_painter.cpp RowsCore; the launcher's
// pages and the lobby's). Pure: host test in launcher/tests/launcher_test.cpp ("list fit").
//
// Design space (1920 x 1080, scaled uniformly into any window, so the fit does not depend on the window size). The
// rows keep the layout's row height and gap when they fit; otherwise both shrink together down to a minimum pitch;
// past that, a window of rows is shown that follows the focus.
#pragma once

#include <algorithm>

namespace JStars::Overlay::ListFit {

struct Fit {
    float row_h = 0.0f;
    float gap = 0.0f;
    int first = 0; // first row shown
    int count = 0; // rows shown (first .. first + count - 1)
};

/// n rows, the focused one (-1 = none), from `top` down to `limit` (the last row's bottom may not pass it).
inline Fit Compute(int n, int focus, float top, float limit, float row_h, float gap, float min_pitch) {
    Fit f{row_h, gap, 0, std::max(n, 0)};
    if (n <= 0 || row_h <= 0.0f) {
        f.count = 0;
        return f;
    }
    const float avail = std::max(limit - top, 0.0f);
    const float need = n * (row_h + gap) - gap;
    if (need <= avail) {
        return f;
    }
    const float kmin = std::min(1.0f, min_pitch / (row_h + gap));
    const float k = std::max(avail - 0.5f, 0.0f) / need; // n rows end just above the limit
    if (k >= kmin) {
        f.row_h = row_h * k;
        f.gap = gap * k;
        return f;
    }
    f.row_h = row_h * kmin;
    f.gap = gap * kmin;
    const float pitch = f.row_h + f.gap;
    f.count = std::clamp(static_cast<int>((avail + f.gap) / pitch), 1, n);
    const int fo = std::clamp(focus, 0, n - 1);
    f.first = std::clamp(fo - f.count / 2, 0, n - f.count);
    return f;
}

/// The bottom of the last row shown.
inline float Bottom(const Fit& f, float top) {
    return f.count <= 0 ? top : top + f.count * (f.row_h + f.gap) - f.gap;
}

} // namespace JStars::Overlay::ListFit
