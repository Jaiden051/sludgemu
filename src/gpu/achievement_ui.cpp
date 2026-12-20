#include "gpu/achievement_ui.h"

#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "hle/xgameruntime/achievement_art.h"
#include "hle/xgameruntime/achievements.h"
#include "imgui.h"

namespace {
Achievement toast;
double started;
float toast_duration() {
    return toast.rare ? 8.f : 5.f;
}

void start_toast(double now) {
    started = now;
    wchar_t base[MAX_PATH], file[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    // Async PlaySound can report success before it discovers a missing file.
    if (n && n < MAX_PATH &&
        _snwprintf_s(file, MAX_PATH, _TRUNCATE, L"%s\\sludgemu\\%s", base,
                     toast.rare ? L"achievement-rare.wav" : L"achievement.wav") >= 0 &&
        GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES &&
        PlaySoundW(file, nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT | SND_NOSTOP))
        return;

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

// A cut gem: offset its table and facets as the light moves across the face.
void diamond(ImDrawList* dl, ImVec2 c, float r, float t, float alpha) {
    float turn = std::sin(t * 3.5f);
    auto point = [&](float x, float y) { return ImVec2(c.x + x * r, c.y + y * r); };
    auto white = IM_COL32(255, 255, 255, (int)(255 * alpha));
    auto left = point(-1, -.28f), right = point(1, -.28f), tip = point(0, .96f);
    auto top_l = point(-.57f, -.8f), top_r = point(.57f, -.8f);
    auto l = point(-.44f + turn * .22f, -.28f), m = point(turn * .25f, -.8f);
    auto b = point(.44f + turn * .22f, -.28f);
    dl->AddTriangleFilled(left, right, tip, IM_COL32(140, 255, 235, (int)(100 * alpha)));
    dl->AddTriangleFilled(l, b, tip, IM_COL32(240, 255, 255, (int)((120 + 70 * turn) * alpha)));
    dl->AddQuadFilled(left, top_l, top_r, right, IM_COL32(255, 255, 255, (int)(175 * alpha)));
    ImVec2 outline[] = {left, top_l, top_r, right, tip};
    dl->AddPolyline(outline, 5, white, r * .09f, ImDrawFlags_Closed);
    dl->AddLine(left, right, white, r * .07f);
    for (auto v : {l, b}) {
        dl->AddLine(m, v, white, r * .065f);
        dl->AddLine(v, tip, white, r * .065f);
    }
    float flash = std::max(0.f, std::cos(t * 4.f)) * .34f;
    if (flash > 0) {
        ImVec2 s = point(.76f, -.62f);
        float d = flash * r;
        dl->AddLine(ImVec2(s.x - d, s.y), ImVec2(s.x + d, s.y), white, r * .08f);
        dl->AddLine(ImVec2(s.x, s.y - d), ImVec2(s.x, s.y + d), white, r * .08f);
    }
}

constexpr int art_width = 80, art_height = 45;
std::unordered_map<std::wstring, ImFontAtlasRectId> art;
} // namespace

void achievement_art_init(ImFontAtlas* atlas) {
    art.clear();
    std::vector<Achievement> list;
    u64 version = 0;
    achievements_snapshot(list, version);
    for (const Achievement& a : list) {
        if (art.size() >= 256) // Limit the packed pixels to 3.52 MiB.
            break;
        // Reserve secret art too: an unlock can reveal it without modifying an in-flight atlas.
        if (a.icon_path.empty() || art.contains(a.icon_path))
            continue;
        ImFontAtlasRectId rect = atlas->AddCustomRect(art_width, art_height);
        if (rect == ImFontAtlasRectId_Invalid)
            break;
        art.emplace(a.icon_path, rect);
    }
}

void achievement_art_ready() {
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImTextureData* tex = atlas->TexData;
    std::erase_if(art, [&](const auto& entry) {
        ImFontAtlasRect r;
        return !tex || !tex->Pixels || tex->Format != ImTextureFormat_RGBA32 ||
               !atlas->GetCustomRect(entry.second, &r) ||
               !achievement_pixels(entry.first.c_str(), (u8*)tex->GetPixelsAt(r.x, r.y), art_width,
                                   art_height, (u32)tex->GetPitch());
    });
}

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
    if (!toast.name.empty() && now - started >= toast_duration())
        toast = {};
    if (toast.name.empty()) {
        if (!achievements_take_toast(toast))
            return;
        start_toast(now);
    }
    // Expand the trophy medallion into a capsule, then reverse the motion on dismissal.
    float t = (float)(now - started);
    float phase = std::min(t, toast_duration() - t);
    float alpha = ease(phase / .18f);
    float open = ease((phase - (toast.rare ? .65f : .18f)) / .34f);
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
    char rarity[64];
    const char* label = toast.rare ? "Rare achievement unlocked" : "Achievement unlocked";
    if (toast.rare && toast.rarity_percent >= 0) {
        snprintf(rarity, sizeof(rarity), "Rare achievement unlocked  (%.2f%%)", toast.rarity_percent);
        label = rarity;
    }
    float label_width = regular->CalcTextSizeA(18 * scale, FLT_MAX, 0, label).x;
    float full = std::max(340 * scale, 125 * scale + std::max(label_width, length + prefix + (*end ? 20 * scale : 0)));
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
    if (toast.rare) {
        float pulse = std::fmod(t * .75f, 1.f);
        dl->AddCircle(ImVec2(x + r, y), r * (.65f + .34f * pulse),
                      IM_COL32(205, 255, 248, (int)(180 * alpha * (1 - pulse))), 0, 2 * scale);
        diamond(dl, ImVec2(x + r, y), 22 * scale * ease(t / .36f), t, alpha);
    } else {
        achievement_trophy(dl, ImVec2(x + r, y), 19 * scale, white);
    }
    if (open <= .62f)
        return;
    float reveal = ease((open - .62f) / .38f);
    white = IM_COL32(255, 255, 255, (int)(255 * reveal));
    float tx = x + (76 + 12 * reveal) * scale;
    dl->PushClipRect(ImVec2(tx, a.y), ImVec2(b.x - 24 * scale, b.y), true);
    dl->AddText(regular, 18 * scale, ImVec2(tx, y - 23 * scale), white, label);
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

namespace {
constexpr ImU32 earned = IM_COL32(124, 219, 108, 255);
constexpr ImU32 muted = IM_COL32(190, 195, 199, 255);
constexpr const char* tiers[] = {"All tiers", "Unranked", "Bronze", "Silver", "Gold", "Platinum"};
constexpr ImU32 metal[] = {muted, IM_COL32(242, 165, 109, 255), IM_COL32(211, 222, 237, 255),
                           IM_COL32(255, 207, 87, 255), IM_COL32(118, 231, 244, 255)};
enum Status { All, Locked, InProgress, Unlocked };
constexpr const char* statuses[] = {"All statuses", "Locked", "In progress", "Unlocked"};

bool matches(const Achievement& a, int tier, int status) {
    if (tier && tier != (int)a.medal + 1)
        return false;
    switch (status) {
    case Locked:     return !a.unlocked;
    case InProgress: return !a.unlocked && a.progress;
    case Unlocked:   return a.unlocked != 0;
    default:         return true;
    }
}

void progress_line(ImVec2 p, float width, float height, float fraction) {
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + height), IM_COL32(91, 96, 99, 255), height / 2);
    if (fraction > 0)
        dl->AddRectFilled(p, ImVec2(p.x + width * fraction, p.y + height), earned, height / 2);
}

void achievement_card(const Achievement& a, ImFont* heading) {
    const bool hidden = a.secret && !a.unlocked;
    const char* name = hidden ? "Secret achievement" : a.name.c_str();
    const char* description = hidden ? "Hidden until unlocked" :
        !a.unlocked && !a.locked_description.empty() ? a.locked_description.c_str() : a.description.c_str();
    const float h = ImGui::GetFontSize(), detail_size = h * .9f, pad = h * .7f;
    const float width = ImGui::GetContentRegionAvail().x;
    ImFont* regular = ImGui::GetFont();
    char score[24] = {};
    if (a.score)
        snprintf(score, sizeof(score), "%u G", a.score);
    float sw = heading->CalcTextSizeA(h, FLT_MAX, 0, score).x;
    float body = std::max(h, width - h * 5);
    float title_width = std::max(h, body - sw - pad);
    float title_h = heading->CalcTextSizeA(h, FLT_MAX, title_width, name).y;
    float desc_h = *description ? regular->CalcTextSizeA(detail_size, FLT_MAX, body, description).y + h * .3f : 0;
    float height = pad * 2 + title_h + desc_h + h * 1.65f;
    if (a.rarity_percent >= 0)
        height += h * 1.2f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    if (!ImGui::IsItemVisible())
        return;

    auto* dl = ImGui::GetWindowDrawList();
    float right = p.x + width - pad, x = right - body, bottom = p.y + height;
    ImU32 color = metal[(int)a.medal];
    dl->AddRectFilled(p, ImVec2(p.x + width, bottom), IM_COL32(43, 46, 49, 245), h * .32f);
    ImVec2 icon(p.x + 2.1f * h, p.y + height / 2);
    ImFontAtlasRect art_rect;
    auto card_art = hidden ? art.end() : art.find(a.icon_path);
    if (card_art != art.end() && ImGui::GetIO().Fonts->GetCustomRect(card_art->second, &art_rect)) {
        // Native card art from the reserved atlas rectangle, cropped to the icon column.
        float aw = h * 3.2f, ah = aw * art_height / art_width;
        ImVec2 lo(icon.x - aw * .5f, icon.y - ah * .5f), hi(icon.x + aw * .5f, icon.y + ah * .5f);
        dl->AddImageRounded(ImGui::GetIO().Fonts->TexRef, lo, hi, art_rect.uv0, art_rect.uv1,
                            IM_COL32_WHITE, h * .28f);
        dl->AddRect(lo, hi, color, h * .28f, 0, h * .07f);
    } else {
        dl->AddCircleFilled(icon, h * 1.48f, IM_COL32(25, 27, 30, 255));
        dl->AddCircle(icon, h * 1.45f, color, 0, h * .09f);
        if (a.rare)
            diamond(dl, icon, h * .94f, 0, 1);
        else
            achievement_trophy(dl, icon, h * .83f, color);
    }
    dl->AddText(heading, h, ImVec2(x, p.y + pad), IM_COL32_WHITE, name, nullptr, title_width);
    dl->AddText(heading, h, ImVec2(right - sw, p.y + pad), IM_COL32_WHITE, score);
    if (*description)
        dl->AddText(regular, detail_size, ImVec2(x, p.y + pad + title_h + h * .3f), muted, description, nullptr, body);

    float y = bottom - pad - detail_size;
    if (a.rarity_percent >= 0) {
        char rarity[64];
        snprintf(rarity, sizeof(rarity), "%s%.2f%% of players unlocked", a.rare ? "Rare  " : "", a.rarity_percent);
        dl->AddText(regular, detail_size, ImVec2(x, y - h * 1.2f), muted, rarity);
    }
    dl->AddText(heading, detail_size, ImVec2(x, y), color, tiers[(int)a.medal + 1]);
    char state[48];
    if (a.unlocked) {
        time_t when = (time_t)a.unlocked;
        tm date = {};
        localtime_s(&date, &when);
        strftime(state, sizeof(state), "Unlocked  %Y-%m-%d", &date);
    } else if (a.progress) {
        snprintf(state, sizeof(state), "In progress  %u%%", a.progress);
    } else {
        snprintf(state, sizeof(state), "Locked");
    }
    float state_width = regular->CalcTextSizeA(detail_size, FLT_MAX, 0, state).x;
    dl->AddText(regular, detail_size, ImVec2(right - state_width, y), a.unlocked ? earned : muted, state);
    if (a.progress)
        progress_line(ImVec2(x, bottom - h * .32f), body, h * .15f, a.progress / 100.f);
}
} // namespace

void achievement_page(ImFont* heading) {
    static std::vector<Achievement> list;
    static u64 version;
    static int tier, status;
    achievements_snapshot(list, version);
    if (!heading)
        heading = ImGui::GetFont();
    float h = ImGui::GetFontSize(), width = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(heading, 0);
    ImGui::TextUnformatted("Achievements");
    ImGui::PopFont();
    float preview_x = width - ImGui::CalcTextSize("Preview notification").x - ImGui::CalcTextSize("Preview rare").x
                      - ImGui::GetStyle().FramePadding.x * 4 - ImGui::GetStyle().ItemSpacing.x;
    if (preview_x > ImGui::GetItemRectSize().x + h)
        ImGui::SameLine(preview_x);
    ImGui::BeginDisabled(achievement_toast_active());
    if (ImGui::Button("Preview notification")) {
        toast = {"", "First steps", "", 10};
        start_toast(ImGui::GetTime());
    }
    ImGui::SameLine();
    if (ImGui::Button("Preview rare")) {
        toast = {"", "Against the odds", "", 50};
        toast.rare = true;
        start_toast(ImGui::GetTime());
    }
    ImGui::EndDisabled();
    if (!achievements_title_id()) {
        ImGui::TextWrapped("Local achievements are unavailable for this title.");
        return;
    }
    if (list.empty()) {
        ImGui::TextWrapped("No achievements yet. Progress appears here when the game reports it.");
        return;
    }

    u32 count = 0;
    u64 score = 0, total = 0;
    for (const auto& a : list) {
        total += a.score;
        if (a.unlocked) {
            ++count;
            score += a.score;
        }
    }
    ImGui::Text("%u / %zu unlocked", count, list.size());
    if (total) {
        ImGui::SameLine();
        ImGui::TextDisabled("  %llu / %llu G", (unsigned long long)score, (unsigned long long)total);
    }
    float local_x = width - ImGui::CalcTextSize("Local only").x;
    if (ImGui::GetItemRectMax().x + h < ImGui::GetCursorScreenPos().x + local_x) {
        ImGui::SameLine(local_x);
        ImGui::TextDisabled("Local only");
    }
    progress_line(ImGui::GetCursorScreenPos(), width, h * .25f, (float)count / list.size());
    ImGui::Dummy(ImVec2(width, h * .25f));

    float half = (width - ImGui::GetStyle().ItemSpacing.x) * .5f;
    ImGui::SetNextItemWidth(half);
    bool changed = ImGui::Combo("##tier", &tier, tiers, ARRAY_COUNT(tiers));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(half);
    changed |= ImGui::Combo("##status", &status, statuses, ARRAY_COUNT(statuses));

    // Scroll only the cards so the filters stay reachable even in long catalogs.
    if (ImGui::BeginChild("##achievement-list")) {
        if (changed)
            ImGui::SetScrollY(0);
        bool any = false;
        for (const auto& a : list) {
            if (!matches(a, tier, status))
                continue;
            achievement_card(a, heading);
            any = true;
        }
        if (!any) {
            ImGui::TextDisabled("No achievements match these filters.");
            if (ImGui::Button("Clear filters"))
                tier = status = 0;
        }
    }
    ImGui::EndChild();
}
