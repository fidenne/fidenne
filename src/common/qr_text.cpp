// SPDX-License-Identifier: Apache-2.0
#include "qr_text.hpp"
#include "qrcodegen.hpp"

namespace fidenne {

std::string qr_text(const std::string& text) {
    using qrcodegen::QrCode;
    QrCode qr = QrCode::encodeText(text.c_str(), QrCode::Ecc::MEDIUM);
    int n = qr.getSize(), q = 2;
    auto dark = [&](int x, int y) { return x >= 0 && y >= 0 && x < n && y < n && qr.getModule(x, y); };
    std::string out;
    for (int y = -q; y < n + q; y += 2) {
        std::string line;
        for (int x = -q; x < n + q; ++x) {
            bool top = dark(x, y), bot = dark(x, y + 1);
            // light-on-dark terminals: print light modules as blocks
            if (!top && !bot) line += "█";
            else if (!top && bot) line += "▀";
            else if (top && !bot) line += "▄";
            else line += " ";
        }
        out += line;
        out += '\n';
    }
    return out;
}

} // namespace fidenne
