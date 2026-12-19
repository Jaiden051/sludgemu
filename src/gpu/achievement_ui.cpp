#include "gpu/achievement_ui.h"

#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "common/log.h"
#include "hle/xgameruntime/achievements.h"
#include "imgui.h"

namespace {
Achievement toast;
double started;
constexpr float duration = 5.0f;

void start_toast(double now) {
    started = now;
    // Mono PCM, synthesized once on the presenter thread. WinMM borrows the buffer asynchronously.
    constexpr u32 rate = 22050, bytes = rate * sizeof(s16);
    struct Wave {
        char riff[4] = {'R', 'I', 'F', 'F'};
        u32 length = 36 + bytes;
        char format[8] = {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
        u32 format_size = 16;
        u16 encoding = WAVE_FORMAT_PCM, channels = 1;
        u32 sample_rate = rate, byte_rate = bytes;
        u16 alignment = sizeof(s16), bits = 16;
        char data[4] = {'d', 'a', 't', 'a'};
        u32 data_size = bytes;
        s16 samples[rate];
    };
    static const Wave chime = [] {
        Wave wave;
        static_assert(sizeof(Wave) == 44 + bytes);
        for (u32 i = 0; i < rate; ++i) {
            float sample = 0, t = (float)i / rate;
            for (float hz : {523.25f, 784.f, 1046.5f}) {
                if (t <= 0)
                    break;
                float phase = 6.2831853f * hz * t;
                float envelope = std::min(t * 160, 1.f) * std::exp(-7.f * t);
                sample += envelope * (std::sin(phase) + .18f * std::sin(2.01f * phase));
                t -= .095f;
            }
            wave.samples[i] = (s16)(7000 * sample * std::min(1.f, (rate - i - 1) / 440.f));
        }
        return wave;
    }();
    if (!PlaySoundA((const char*)&chime, nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT | SND_NOSTOP))
        LOG_W_ONCE("overlay", "could not play achievement chime");
}

float ease(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3 - 2 * x);
}
} // namespace

void achievement_trophy(ImDrawList* dl, ImVec2 center, float radius, u32 color) {
    auto p = [&](float x, float y) { return ImVec2(center.x + radius * x, center.y + radius * y); };
    float line = radius * 0.14f;
    for (float side : {-1.0f, 1.0f}) {
        dl->AddBezierCubic(p(side * .5f, -.62f), p(side * 1.28f, -.81f), p(side * .83f, .12f),
                           p(side * .39f, .06f), color, line);
        dl->AddBezierCubic(p(side * .53f, -.8f), p(side * .53f, -.2f), p(side * .48f, .35f),
                           p(0, .35f), color, line);
    }
    dl->AddLine(p(-.6f, -.8f), p(.6f, -.8f), color, line);
    dl->AddLine(p(0, .35f), p(0, .8f), color, line);
    dl->AddLine(p(-.45f, .81f), p(.45f, .81f), color, line);
}

bool achievement_toast_active() {
    return !toast.name.empty() || achievements_pending();
}

void achievement_toast(ImFont* heading) {
    double now = ImGui::GetTime();
    if (!toast.name.empty() && now - started >= duration)
        toast = {};
    if (toast.name.empty()) {
        if (!achievements_take_toast(toast))
            return;
        start_toast(now);
    }
    // Expand the trophy medallion into a capsule, then reverse the motion on dismissal.
    float t = (float)(now - started);
    float phase = std::min(t, duration - t);
    float alpha = ease(phase / .18f);
    float open = ease((phase - .18f) / .34f);
    if (!alpha)
        return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 screen = ImGui::GetIO().DisplaySize;
    float scale = std::min(screen.x / 550.f, std::max(.8f, screen.y / 1080.f));
    float r = 40 * scale;
    ImFont* regular = ImGui::GetFont();
    if (!heading)
        heading = regular;
    float size = 21 * scale;
    char score[32] = {};
    if (toast.score)
        snprintf(score, sizeof(score), "%u", toast.score);
    float points = heading->CalcTextSizeA(size, FLT_MAX, 0, score).x;
    float prefix = toast.score ? points + 48 * scale : 0;
    const char* text = toast.name.c_str();
    const char* end = nullptr;
    float length = heading->CalcTextSizeA(size, 390 * scale - prefix, 0, text, nullptr, &end).x;
    float full = std::max(340 * scale, 125 * scale + length + prefix + (*end ? 20 * scale : 0));
    float w = 2 * r + open * (full - 2 * r);
    u32 pos = achievements_position();
    float margin = 30 * scale;
    float x = pos % 3 == 1 ? margin : pos % 3 == 2 ? screen.x - margin - w : (screen.x - w) * .5f;
    float inset = r + margin + (alpha - 1) * r;
    float y = pos >= 3 ? inset : screen.y - inset;
    ImVec2 a(x, y - r), b(x + w, y + r);
    auto white = IM_COL32(255, 255, 255, (int)(255 * alpha));
    dl->AddRectFilled(ImVec2(x - 2 * scale, a.y + 2 * scale), ImVec2(b.x + 2 * scale, b.y + 5 * scale),
                      IM_COL32(0, 0, 0, (int)(65 * alpha)), r + 2 * scale);
    dl->AddRectFilled(a, b, IM_COL32(16, 124, 16, (int)(255 * alpha)), r);
    dl->AddCircleFilled(ImVec2(x + r, y), r * .8f, IM_COL32(0, 0, 0, (int)(38 * alpha)));
    achievement_trophy(dl, ImVec2(x + r, y), 19 * scale, white);
    if (open <= .62f)
        return;
    float reveal = ease((open - .62f) / .38f);
    white = IM_COL32(255, 255, 255, (int)(255 * reveal));
    float tx = x + (76 + 12 * reveal) * scale;
    dl->PushClipRect(ImVec2(tx, a.y), ImVec2(b.x - 24 * scale, b.y), true);
    dl->AddText(regular, 18 * scale, ImVec2(tx, y - 23 * scale), white, "Achievement unlocked");
    if (toast.score) {
        dl->AddText(heading, size, ImVec2(tx, y + scale), white, score);
        ImVec2 g(tx + points + 15 * scale, y + 12 * scale);
        dl->AddCircle(g, 9 * scale, white, 0, 1.6f * scale);
        // Center the ink, not the advance or line height. Keep the same subpixel center as the ring.
        float glyph_size = 14 * scale;
        ImFontBaked* baked = heading->GetFontBaked(glyph_size);
        const ImFontGlyph* glyph = baked->FindGlyph('G');
        float half_scale = glyph_size / (2 * baked->Size);
        ImVec2 origin(g.x - (glyph->X0 + glyph->X1) * half_scale,
                      g.y - (glyph->Y0 + glyph->Y1) * half_scale);
        ImDrawListFlags flags = dl->Flags;
        dl->Flags |= ImDrawListFlags_TextNoPixelSnap;
        dl->AddText(heading, glyph_size, origin, white, "G");
        dl->Flags = flags;
        dl->AddCircleFilled(ImVec2(g.x + 20 * scale, g.y), 2 * scale, white);
    }
    dl->AddText(heading, size, ImVec2(tx + prefix, y + scale), white, text, end);
    if (*end)
        dl->AddText(heading, size, ImVec2(tx + prefix + length, y + scale), white, "...");
    dl->PopClipRect();
}

void achievement_page(ImFont* heading) {
    static std::vector<Achievement> list;
    static u64 version;
    achievements_snapshot(list, version);
    u32 count = 0;
    u64 score = 0;
    for (const auto& a : list) {
        if (a.unlocked) {
            ++count;
            score += a.score;
        }
    }
    ImGui::SeparatorText("Achievements");
    ImGui::BeginDisabled(achievement_toast_active());
    if (ImGui::Button("Preview notification")) {
        toast = {"", "First steps", "", 10};
        start_toast(ImGui::GetTime());
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    if (!achievements_title_id()) {
        ImGui::TextWrapped("Local achievements are unavailable for this title.");
        return;
    }
    if (list.empty()) {
        ImGui::TextWrapped("No achievements yet. Progress appears here when the game reports it.");
        return;
    }
    ImGui::Text("%u unlocked   /   %llu G", count, (unsigned long long)score);
    ImGui::SameLine();
    ImGui::TextDisabled("Local only");
    for (const auto& a : list) {
        bool hidden = a.secret && !a.unlocked;
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        float h = ImGui::GetFontSize();
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImU32 ink = a.unlocked ? IM_COL32(113, 220, 106, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled);
        achievement_trophy(ImGui::GetWindowDrawList(), ImVec2(p.x + h, p.y + h), h * .8f, ink);
        ImGui::Indent(h * 2.6f);
        if (heading)
            ImGui::PushFont(heading, 0);
        ImGui::TextWrapped("%s", hidden ? "Secret achievement" : a.name.c_str());
        if (heading)
            ImGui::PopFont();
        if (hidden || !a.description.empty())
            ImGui::TextWrapped("%s", hidden ? "Hidden until unlocked" : a.description.c_str());
        ImGui::TextDisabled("%s", a.unlocked ? "Unlocked" : "Locked");
        if (a.score) {
            ImGui::SameLine();
            ImGui::TextDisabled("%u G", a.score);
        }
        if (!a.unlocked && a.progress)
            ImGui::ProgressBar(a.progress / 100.f, ImVec2(-1, h));
        ImGui::Unindent(h * 2.6f);
    }
}
