#pragma once
// Calling engine UFunctions with struct parameters, and drawing on the HUD canvas.
//
// ParamCall caches a UFunction's parameter layout so it can be called many times a frame with
// raw values written by parameter name (FLinearColor, FVector, FVector2D, FHitResult...).
// HudPainter draws lines, rectangles and text; it must only be used while the HUD is drawing
// (inside AHUD::ReceiveDrawHUD), when the canvas is valid.

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/UObject.hpp>

namespace hud
{
    using namespace RC;
    using namespace RC::Unreal;

    class ParamCall
    {
      public:
        bool bind(UObject* any_instance, const CharType* function)
        {
            m_fn = any_instance ? any_instance->GetFunctionByNameInChain(function) : nullptr;
            if (!m_fn) return false;
            m_buf.assign(static_cast<size_t>(m_fn->GetParmsSize()) / 8 + 2, 0);
            m_props.clear();
            for (FProperty* p : TFieldRange<FProperty>(m_fn, EFieldIterationFlags::None))
                if (p->HasAnyPropertyFlags(CPF_Parm)) m_props[p->GetName()] = p;
            return true;
        }
        bool ok() const { return m_fn != nullptr; }
        void clear() { std::fill(m_buf.begin(), m_buf.end(), 0); }

        // Pointer to a parameter's storage (or null). Inner struct fields: field(param, name).
        uint8_t* param(const StringType& name)
        {
            auto it = m_props.find(name);
            return it == m_props.end() ? nullptr : bytes() + it->second->GetOffset_ForInternal();
        }
        FProperty* prop(const StringType& name)
        {
            auto it = m_props.find(name);
            return it == m_props.end() ? nullptr : it->second;
        }
        template<typename T>
        void set(const StringType& name, const T& v)
        {
            if (auto* p = param(name)) std::memcpy(p, &v, sizeof(T));
        }
        template<typename T>
        T get(const StringType& name)
        {
            T v{};
            if (auto* p = param(name)) std::memcpy(&v, p, sizeof(T));
            return v;
        }
        void call(UObject* target) { target->ProcessEvent(m_fn, bytes()); }

      private:
        uint8_t* bytes() { return reinterpret_cast<uint8_t*>(m_buf.data()); }
        UFunction* m_fn{nullptr};
        std::vector<uint64_t> m_buf;
        std::map<StringType, FProperty*> m_props;
    };

    struct Color
    {
        float r, g, b, a;
    };

    // Draws inside a UUserWidget's OnPaint using WidgetBlueprintLibrary.DrawLine/DrawText, in the
    // widget's local coordinates. The paint context from OnPaint's parameters is copied into each
    // call and copied back afterwards (the draw calls advance its layer).
    class WidgetPainter
    {
      public:
        bool bind(UObject* widget_blueprint_library_cdo)
        {
            m_lib = widget_blueprint_library_cdo;
            m_ok = m_line.bind(m_lib, STR("DrawLine")) && m_text.bind(m_lib, STR("DrawText"));
            m_ftext.bind(m_lib, STR("DrawTextFormatted"));
            return m_ok;
        }
        bool ok() const { return m_ok; }
        bool antialias{true};

        // Text with a real font. ftext is a game-made FText's bytes (never destroyed by us; the
        // callee takes it by const reference). font is a UFont*.
        bool text_font(uint8_t* ctx, size_t ctx_size, const std::vector<uint8_t>& ftext, float x, float y, UObject* font,
                       int32_t size, Color c)
        {
            if (!m_ftext.ok() || !font || ftext.empty()) return false;
            m_ftext.clear();
            auto* cp = m_ftext.param(STR("Context"));
            auto* tp = m_ftext.param(STR("Text"));
            if (!cp || !tp) return false;
            std::memcpy(cp, ctx, ctx_size);
            std::memcpy(tp, ftext.data(), ftext.size());
            const float pos[2] = {x, y};
            if (auto* p = m_ftext.param(STR("Position"))) std::memcpy(p, pos, 8);
            m_ftext.set(STR("Font"), font);
            m_ftext.set(STR("FontSize"), size);
            m_ftext.set(STR("Tint"), c);
            m_ftext.call(m_lib);
            std::memcpy(ctx, cp, ctx_size);
            return true;
        }

        void line(uint8_t* ctx, size_t ctx_size, float x1, float y1, float x2, float y2, Color c, float thickness)
        {
            m_line.clear();
            auto* cp = m_line.param(STR("Context"));
            if (!cp) return;
            std::memcpy(cp, ctx, ctx_size);
            const float a[2] = {x1, y1}, b[2] = {x2, y2};
            if (auto* p = m_line.param(STR("PositionA"))) std::memcpy(p, a, 8);
            if (auto* p = m_line.param(STR("PositionB"))) std::memcpy(p, b, 8);
            m_line.set(STR("Tint"), c);
            m_line.set(STR("bAntiAlias"), antialias);
            m_line.set(STR("Thickness"), thickness);
            m_line.call(m_lib);
            std::memcpy(ctx, cp, ctx_size);
        }

        void text(uint8_t* ctx, size_t ctx_size, const std::wstring& s, float x, float y, Color c)
        {
            m_text.clear();
            auto* cp = m_text.param(STR("Context"));
            auto* sp = m_text.param(STR("InString"));
            if (!cp || !sp) return;
            std::memcpy(cp, ctx, ctx_size);
            auto* str = new (sp) FString(s.c_str());
            const float pos[2] = {x, y};
            if (auto* p = m_text.param(STR("Position"))) std::memcpy(p, pos, 8);
            m_text.set(STR("Tint"), c);
            m_text.call(m_lib);
            str->~FString();
            std::memcpy(ctx, cp, ctx_size);
        }

      private:
        bool m_ok{false};
        UObject* m_lib{nullptr};
        ParamCall m_line, m_text, m_ftext;
    };

    class HudPainter
    {
      public:
        bool bind(UObject* hud_instance)
        {
            m_ok = m_line.bind(hud_instance, STR("DrawLine")) && m_rect.bind(hud_instance, STR("DrawRect")) &&
                   m_text.bind(hud_instance, STR("DrawText"));
            return m_ok;
        }
        bool ok() const { return m_ok; }

        void line(UObject* hud, float x1, float y1, float x2, float y2, Color c, float thickness)
        {
            m_line.clear();
            m_line.set(STR("StartScreenX"), x1);
            m_line.set(STR("StartScreenY"), y1);
            m_line.set(STR("EndScreenX"), x2);
            m_line.set(STR("EndScreenY"), y2);
            m_line.set(STR("LineColor"), c);
            m_line.set(STR("LineThickness"), thickness);
            m_line.call(hud);
        }

        void rect(UObject* hud, float x, float y, float w, float h, Color c)
        {
            m_rect.clear();
            m_rect.set(STR("RectColor"), c);
            m_rect.set(STR("ScreenX"), x);
            m_rect.set(STR("ScreenY"), y);
            m_rect.set(STR("ScreenW"), w);
            m_rect.set(STR("ScreenH"), h);
            m_rect.call(hud);
        }

        // Text goes through an FString parameter that we construct and destroy ourselves
        // (FString with UE4SS is safe; it's FText that must not be).
        void text(UObject* hud, const std::wstring& s, float x, float y, Color c, float scale)
        {
            m_text.clear();
            auto* str_at = m_text.param(STR("Text"));
            if (!str_at) return;
            auto* str = new (str_at) FString(s.c_str());
            m_text.set(STR("TextColor"), c);
            m_text.set(STR("ScreenX"), x);
            m_text.set(STR("ScreenY"), y);
            m_text.set(STR("Scale"), scale);
            m_text.call(hud);
            str->~FString();
        }

      private:
        bool m_ok{false};
        ParamCall m_line, m_rect, m_text;
    };
} // namespace hud
