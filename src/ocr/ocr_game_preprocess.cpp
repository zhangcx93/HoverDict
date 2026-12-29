#include "ocr/ocr_game_preprocess.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace hoverdict {

bool tryBuildOutlinedSubtitleStrip(const CapturedImage& img, CapturedImage& outStrip) {
    outStrip = CapturedImage{};
    if (!img.valid()) return false;

    const float pxScale = std::max(1.0f, img.pixelScale);
    const float dpiScale = std::max(1.0f, (static_cast<float>(img.dpi) / 96.0f) * pxScale);
    const int halfW = static_cast<int>(std::round(360.0f * dpiScale));
    const int halfH = static_cast<int>(std::round(56.0f * dpiScale));
    const int localCx = static_cast<int>(std::lround(static_cast<double>(img.cursorX - img.screenX) * pxScale));
    const int localCy = static_cast<int>(std::lround(static_cast<double>(img.cursorY - img.screenY) * pxScale));

    RectI strip = clampAndRebalanceRect(localCx, localCy, halfW, halfH, { 0, 0, img.width, img.height });
    const int pxStep = static_cast<int>(std::lround(pxScale));
    if (pxStep > 1) {
        strip.left -= (strip.left % pxStep);
        strip.top -= (strip.top % pxStep);
    }
    const int w = strip.width();
    const int h = strip.height();
    if (w < 24 || h < 12) return false;

    const int curX = localCx - strip.left;
    const int curY = localCy - strip.top;
    if (curX < 0 || curX >= w || curY < 0 || curY >= h) return false;

    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> lum(n, 0);
    std::vector<uint8_t> strength(n, 0);
    std::vector<uint8_t> bright(n, 0);

    auto stripPxPtr = [&](int x, int y) -> const uint8_t* {
        return img.bgra.data() + (static_cast<size_t>(strip.top + y) * img.width + strip.left + x) * 4u;
    };

    for (int y = 0; y < h; ++y) {
        const uint8_t* sRow = stripPxPtr(0, y);
        const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(w);
        for (int x = 0; x < w; ++x) {
            const uint8_t b = sRow[x * 4 + 0];
            const uint8_t g = sRow[x * 4 + 1];
            const uint8_t r = sRow[x * 4 + 2];
            const uint8_t l = static_cast<uint8_t>((77u * r + 150u * g + 29u * b) >> 8);
            const uint8_t hi = std::max({ r, g, b });
            const uint8_t lo = std::min({ r, g, b });
            const size_t idx = rowOff + static_cast<size_t>(x);
            lum[idx] = l;
            strength[idx] = std::max<uint8_t>(l, static_cast<uint8_t>((static_cast<uint32_t>(hi) * 7u) >> 3));
            if (l >= 170u || (hi >= 192u && l >= 124u && (hi - lo) >= 44u)) {
                bright[idx] = 1u;
            }
        }
    }

    const int maxCompW = static_cast<int>(std::round(76.0f * dpiScale));
    const int maxCompH = static_cast<int>(std::round(54.0f * dpiScale));
    const int curWinX  = static_cast<int>(std::round(110.0f * dpiScale));
    const int curWinY  = static_cast<int>(std::round(28.0f * dpiScale));

    struct BrightComp {
        size_t offset = 0;
        size_t count = 0;
        int compW = 0;
        int compH = 0;
        int maxStrength = 0;
        int maxR = 0;
        int maxG = 0;
        int maxB = 0;
        int meanR = 0;
        int meanG = 0;
        int meanB = 0;
        bool hasDarkOutline = false;
        bool sameAsBrightSheet = false;
        bool nearCursor = false;
        int outerBgHits = 0;
        int outerCompHits = 0;
    };

    std::vector<uint8_t> visited(n, 0);
    std::vector<int32_t> compMap(n, 0);
    std::vector<int> allCompPixels;
    allCompPixels.reserve(n / 2u);
    std::vector<BrightComp> comps;
    comps.reserve(128);

    uint64_t bgSumR = 0, bgSumG = 0, bgSumB = 0;
    size_t bgArea = 0;

    static constexpr int kDirs4[4][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };

    for (int y0 = 0; y0 < h; ++y0) {
        for (int x0 = 0; x0 < w; ++x0) {
            const size_t startIdx = static_cast<size_t>(y0) * static_cast<size_t>(w) + static_cast<size_t>(x0);
            if (!bright[startIdx] || visited[startIdx]) continue;

            const size_t startOff = allCompPixels.size();
            allCompPixels.push_back(static_cast<int>(startIdx));
            visited[startIdx] = 1u;

            int minX = x0, maxX = x0, minY = y0, maxY = y0;
            bool touchesBorder = false;
            int maxCoreStrength = strength[startIdx];
            int maxR = 0, maxG = 0, maxB = 0;
            uint64_t sumR = 0, sumG = 0, sumB = 0;

            for (size_t qi = startOff; qi < allCompPixels.size(); ++qi) {
                const int idx = allCompPixels[qi];
                const int cy = idx / w;
                const int cx = idx - cy * w;
                if (cx == 0 || cx == w - 1 || cy == 0 || cy == h - 1) touchesBorder = true;
                minX = std::min(minX, cx); maxX = std::max(maxX, cx);
                minY = std::min(minY, cy); maxY = std::max(maxY, cy);
                maxCoreStrength = std::max<int>(maxCoreStrength, strength[static_cast<size_t>(idx)]);

                const uint8_t* px = stripPxPtr(cx, cy);
                sumB += px[0];
                sumG += px[1];
                sumR += px[2];
                maxB = std::max<int>(maxB, px[0]);
                maxG = std::max<int>(maxG, px[1]);
                maxR = std::max<int>(maxR, px[2]);

                for (const auto& d : kDirs4) {
                    const int nx = cx + d[0], ny = cy + d[1];
                    if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                    const size_t nIdx = static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx);
                    if (bright[nIdx] && !visited[nIdx]) {
                        visited[nIdx] = 1u;
                        allCompPixels.push_back(static_cast<int>(nIdx));
                    }
                }
            }

            const size_t area = allCompPixels.size() - startOff;
            const int compW = maxX - minX + 1;
            const int compH = maxY - minY + 1;

            if (touchesBorder || compW > maxCompW || compH > maxCompH) {
                for (size_t qi = startOff; qi < allCompPixels.size(); ++qi) {
                    compMap[static_cast<size_t>(allCompPixels[qi])] = -1;
                }
                bgSumR += sumR;
                bgSumG += sumG;
                bgSumB += sumB;
                bgArea += area;
                allCompPixels.resize(startOff);
                continue;
            }

            if (area < 3u || compH < 2) {
                allCompPixels.resize(startOff);
                continue;
            }

            const int32_t cid = static_cast<int32_t>(comps.size() + 1);
            for (size_t qi = startOff; qi < allCompPixels.size(); ++qi) {
                compMap[static_cast<size_t>(allCompPixels[qi])] = cid;
            }

            BrightComp bc{};
            bc.offset = startOff;
            bc.count = area;
            bc.compW = compW;
            bc.compH = compH;
            bc.maxStrength = maxCoreStrength;
            bc.maxR = maxR;
            bc.maxG = maxG;
            bc.maxB = maxB;
            bc.meanR = static_cast<int>((sumR + area / 2u) / area);
            bc.meanG = static_cast<int>((sumG + area / 2u) / area);
            bc.meanB = static_cast<int>((sumB + area / 2u) / area);
            comps.push_back(bc);
        }
    }

    const bool hasBrightBg = (bgArea * 100u >= n * 25u);
    const int bgMeanR = hasBrightBg ? static_cast<int>((bgSumR + bgArea / 2u) / bgArea) : -100;
    const int bgMeanG = hasBrightBg ? static_cast<int>((bgSumG + bgArea / 2u) / bgArea) : -100;
    const int bgMeanB = hasBrightBg ? static_cast<int>((bgSumB + bgArea / 2u) / bgArea) : -100;
    const int bgChroma = hasBrightBg
        ? (std::max({ bgMeanR, bgMeanG, bgMeanB }) - std::min({ bgMeanR, bgMeanG, bgMeanB }))
        : 0;

    for (size_t ci = 0; ci < comps.size(); ++ci) {
        auto& bc = comps[ci];
        const int32_t selfId = static_cast<int32_t>(ci + 1);
        const int bcChroma = std::max({ bc.meanR, bc.meanG, bc.meanB }) - std::min({ bc.meanR, bc.meanG, bc.meanB });
        bc.sameAsBrightSheet =
            hasBrightBg &&
            bc.maxR <= bgMeanR + 10 &&
            bc.maxG <= bgMeanG + 10 &&
            bc.maxB <= bgMeanB + 10 &&
            std::abs(bcChroma - bgChroma) <= 28;

        int perimTotal = 0;
        int perimDark = 0;
        for (size_t k = 0; k < bc.count; ++k) {
            const int idx = allCompPixels[bc.offset + k];
            const int cy = idx / w;
            const int cx = idx - cy * w;
            if (std::abs(cx - curX) <= curWinX && std::abs(cy - curY) <= curWinY) {
                bc.nearCursor = true;
            }
            for (const auto& d : kDirs4) {
                const int nx = cx + d[0], ny = cy + d[1];
                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                const size_t nIdx = static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx);
                if (bright[nIdx]) continue;
                ++perimTotal;
                int edgeMinL = lum[nIdx];
                const int nx2 = cx + d[0] * 2, ny2 = cy + d[1] * 2;
                if (nx2 >= 0 && nx2 < w && ny2 >= 0 && ny2 < h) {
                    edgeMinL = std::min<int>(edgeMinL, lum[static_cast<size_t>(ny2) * static_cast<size_t>(w) + static_cast<size_t>(nx2)]);
                }
                if (edgeMinL <= 104 && (bc.maxStrength - edgeMinL) >= 78) {
                    ++perimDark;
                    const int maxStep = std::max(8, static_cast<int>(std::round(8.0f * dpiScale)));
                    for (int step = 2; step <= maxStep; ++step) {
                        const int ox = cx + d[0] * step, oy = cy + d[1] * step;
                        if (ox < 0 || ox >= w || oy < 0 || oy >= h) break;
                        const int32_t oid = compMap[static_cast<size_t>(oy) * static_cast<size_t>(w) + static_cast<size_t>(ox)];
                        if (oid == -1) { ++bc.outerBgHits; break; }
                        if (oid > 0 && oid != selfId) { ++bc.outerCompHits; break; }
                    }
                }
            }
        }
        bc.hasDarkOutline = (perimTotal >= 6 && perimDark * 100 >= perimTotal * 62);
    }

    const int minRequiredCore = std::max(14, static_cast<int>(std::round(16.0f * dpiScale)));
    std::vector<uint8_t> core(n, 0);
    int cursorCorePixels = 0;
    int cursorGlyphComponents = 0;

    auto markAccepted = [&](const BrightComp& bc) {
        for (size_t k = 0; k < bc.count; ++k) {
            const int idx = allCompPixels[bc.offset + k];
            core[static_cast<size_t>(idx)] = 1u;
            const int cy = idx / w;
            const int cx = idx - cy * w;
            if (std::abs(cx - curX) <= curWinX && std::abs(cy - curY) <= curWinY) {
                ++cursorCorePixels;
            }
        }
        if (bc.nearCursor) ++cursorGlyphComponents;
    };

    for (const auto& bc : comps) {
        if (bc.hasDarkOutline && !bc.sameAsBrightSheet) {
            markAccepted(bc);
        }
    }

    // Snowfield fallback: white outlined subtitles over a pure white background (bgMean >= 232),
    // rejecting counter-space holes of dark non-outlined ink on white paper where most dark ink has no bright core.
    if ((cursorCorePixels < minRequiredCore || cursorGlyphComponents < 2) &&
        hasBrightBg && std::max({ bgMeanR, bgMeanG, bgMeanB }) >= 232) {
        std::fill(core.begin(), core.end(), 0u);
        cursorCorePixels = 0;
        cursorGlyphComponents = 0;
        int maxCursorCoreH = 0;
        for (const auto& bc : comps) {
            if (!bc.hasDarkOutline) continue;
            if (bc.sameAsBrightSheet && bc.outerCompHits >= 4 && bc.outerCompHits >= bc.outerBgHits * 2) {
                continue;
            }
            markAccepted(bc);
            if (bc.nearCursor) maxCursorCoreH = std::max(maxCursorCoreH, bc.compH);
        }

        if (cursorCorePixels >= minRequiredCore && cursorGlyphComponents >= 2) {
            int cursorDarkPixels = 0, cursorDarkNearCore = 0;
            int minDarkY = h, maxDarkY = -1;
            const int nearR = std::max(5, static_cast<int>(std::round(5.0f * dpiScale)));
            const int xLo = std::max(0, curX - curWinX), xHi = std::min(w - 1, curX + curWinX);
            const int yLo = std::max(0, curY - curWinY), yHi = std::min(h - 1, curY + curWinY);
            for (int y = yLo; y <= yHi; ++y) {
                const size_t rOff = static_cast<size_t>(y) * static_cast<size_t>(w);
                for (int x = xLo; x <= xHi; ++x) {
                    if (lum[rOff + static_cast<size_t>(x)] > 115u) continue;
                    ++cursorDarkPixels;
                    minDarkY = std::min(minDarkY, y);
                    maxDarkY = std::max(maxDarkY, y);
                    const int ny0 = std::max(0, y - nearR), ny1 = std::min(h - 1, y + nearR);
                    const int nx0 = std::max(0, x - nearR), nx1 = std::min(w - 1, x + nearR);
                    bool touchesCore = false;
                    for (int ny = ny0; ny <= ny1 && !touchesCore; ++ny) {
                        const uint8_t* cRow = core.data() + static_cast<size_t>(ny) * static_cast<size_t>(w);
                        for (int nx = nx0; nx <= nx1; ++nx) {
                            if (cRow[nx]) { touchesCore = true; break; }
                        }
                    }
                    if (touchesCore) ++cursorDarkNearCore;
                }
            }
            const int darkBandH = (maxDarkY >= minDarkY) ? (maxDarkY - minDarkY + 1) : 0;
            const bool validSnowOutline =
                cursorDarkPixels > 0 &&
                cursorDarkNearCore * 100 >= cursorDarkPixels * 70 &&
                cursorCorePixels * 100 >= cursorDarkPixels * 14 &&
                darkBandH >= 8 &&
                maxCursorCoreH * 100 >= darkBandH * 45;
            if (!validSnowOutline) {
                return false;
            }
        }
    }

    if (cursorCorePixels < minRequiredCore || cursorGlyphComponents < 2) {
        return false;
    }

    outStrip = img.cloneMetadata();
    outStrip.width = w;
    outStrip.height = h;
    outStrip.screenX = img.screenX + static_cast<int>(std::lround(static_cast<double>(strip.left) / pxScale));
    outStrip.screenY = img.screenY + static_cast<int>(std::lround(static_cast<double>(strip.top) / pxScale));
    outStrip.bgra.assign(n * 4u, 255u);

    for (int y = 0; y < h; ++y) {
        const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(w);
        uint8_t* dRow = outStrip.bgra.data() + rowOff * 4u;
        for (int x = 0; x < w; ++x) {
            const size_t idx = rowOff + static_cast<size_t>(x);
            uint8_t ink = 255u;
            if (core[idx]) {
                ink = 18u;
            } else if (x > 0 && x + 1 < w && y > 0 && y + 1 < h) {
                const int nb4 = core[idx - 1] + core[idx + 1] +
                                core[idx - static_cast<size_t>(w)] + core[idx + static_cast<size_t>(w)];
                if (nb4 >= 2) {
                    ink = 132u;
                } else if (nb4 == 1 && lum[idx] >= 120u) {
                    ink = 188u;
                }
            }
            dRow[x * 4 + 0] = ink;
            dRow[x * 4 + 1] = ink;
            dRow[x * 4 + 2] = ink;
            dRow[x * 4 + 3] = 255u;
        }
    }
    return true;
}

} // namespace hoverdict
