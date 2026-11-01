// PaneCast — Windows yayıncısı: kodlama çerçevesi hesabı.
// Mac VideoGeometry.swift'in transient versiyonu (birebir davranış): pencere piksel
// boyutunu profil kutusuna ORANI BOZMADAN sığdıran 16'ya hizalı boyut. TV görüntüyü
// panele olduğu gibi gerdiği (Mac ölçümü Src[1072 944] → dst{0 0 1920 1080}) için
// kaynakta en-boy oranı korunmalı; siyah dolgu yalnız ekstrem oranlarda.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace atvm {

struct Size {
    int width = 0;
    int height = 0;
};

class VideoGeometry {
public:
    static constexpr int kMinLong = 640;   // ölçüldü: küçük çerçevede HW çözücü render=0
    static constexpr int kMinShort = 360;
    static constexpr double kTightTolerance = 0.0025;
    static constexpr double kTolerance = 0.01;
    static constexpr int kOvershoot = 32;  // 16'lık bloğun iki katı yukarı yuvarlama payı

    static Size EncodeSize(int pw, int ph, int boxW, int boxH) {
        if (pw < 1 || ph < 1) return Size{boxW, boxH};
        const double aspect = static_cast<double>(pw) / ph;
        const bool landscape = pw >= ph;
        const int minW = landscape ? kMinLong : kMinShort;
        const int minH = landscape ? kMinShort : kMinLong;

        // Tek tip ölçek: yalnız küçült, kutuya sığdır (esnetme yok).
        const double down = std::min({1.0, static_cast<double>(boxW) / pw,
                                      static_cast<double>(boxH) / ph});
        double cw = pw * down;
        double ch = ph * down;
        // Çok küçük pencere: oranı koruyarak büyüt (kutu aşılmadan).
        if (cw < minW || ch < minH) {
            const double up = std::max(static_cast<double>(minW) / cw,
                                       static_cast<double>(minH) / ch);
            const double cap = std::min(static_cast<double>(boxW) / cw,
                                        static_cast<double>(boxH) / ch);
            const double k = std::min(up, cap);
            cw *= k;
            ch *= k;
        }

        const bool padW = cw < minW - 0.5;
        const bool padH = ch < minH - 0.5;
        if (padW || padH) {
            return Size{padW ? minW : std::min(boxW, RoundUp16(cw)),
                        padH ? minH : std::min(boxH, RoundUp16(ch))};
        }

        const int maxW = std::min(boxW, std::max(minW, static_cast<int>(std::ceil(cw)) + kOvershoot));
        const int maxH = std::min(boxH, std::max(minH, static_cast<int>(std::ceil(ch)) + kOvershoot));

        struct Candidate { int w, h; double err; bool aligned; };
        std::vector<Candidate> cands;
        auto consider = [&](int w, int h) {
            if (w < minW || w > maxW || h < minH || h > maxH) return;
            if (w % 2 != 0 || h % 2 != 0) return;
            const double err = std::abs(static_cast<double>(w) / h - aspect) / aspect;
            const bool al = IsAligned(w, boxW, minW) && IsAligned(h, boxH, minH);
            cands.push_back({w, h, err, al});
        };
        for (int w = minW; w <= maxW; w += 2) {
            const int h = EvenRound(static_cast<double>(w) / aspect);
            consider(w, h);
            consider(w, h - 2);
            consider(w, h + 2);
        }
        for (int h = minH; h <= maxH; h += 2) {
            const int w = EvenRound(static_cast<double>(h) * aspect);
            consider(w, h);
            consider(w - 2, h);
            consider(w + 2, h);
        }

        // En büyük alan; eşitlikte en düşük oran hatası. Hizalı → sık tolerans → gevşek →
        // en az hatalı aday sırasıyla ara (Mac'teki best() zinciri).
        auto best = [](const std::vector<Candidate>& pool) -> Candidate {
            Candidate b = pool[0];
            for (const Candidate& c : pool) {
                const long long ab = 1LL * b.w * b.h, ac = 1LL * c.w * c.h;
                if (ac != ab ? ac > ab : b.err > c.err) b = c;
            }
            return b;
        };
        std::vector<Candidate> alignedTight, alignedLoose, loose;
        for (const Candidate& c : cands) {
            if (c.aligned && c.err <= kTightTolerance) alignedTight.push_back(c);
            if (c.aligned && c.err <= kTolerance) alignedLoose.push_back(c);
            if (c.err <= kTolerance) loose.push_back(c);
        }
        if (!alignedTight.empty()) { const Candidate p = best(alignedTight); return {p.w, p.h}; }
        if (!alignedLoose.empty()) { const Candidate p = best(alignedLoose); return {p.w, p.h}; }
        if (!loose.empty()) { const Candidate p = best(loose); return {p.w, p.h}; }
        if (!cands.empty()) {
            const Candidate p = *std::min_element(
                cands.begin(), cands.end(),
                [](const Candidate& a, const Candidate& b) { return a.err < b.err; });
            return {p.w, p.h};
        }
        return Size{std::min(boxW, EvenRound(cw)), std::min(boxH, EvenRound(ch))};
    }

private:            // NOLINT(readability-redundant-access-specifiers)
    static bool IsAligned(int v, int box, int minimum) {
        return v % 16 == 0 || v == box || v == minimum;
    }
    static int EvenRound(double v) {
        return static_cast<int>(std::lround(v / 2)) * 2;
    }
    static int RoundUp16(double v) {
        return std::max(1, static_cast<int>(std::ceil(v / 16))) * 16;
    }
};

}  // namespace atvm
