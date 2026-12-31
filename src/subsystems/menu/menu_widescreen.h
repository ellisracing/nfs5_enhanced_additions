#pragma once

// Widescreen front end.
// Menus are authored at 640x480. Once the front end runs at the live resolution the
// 3D room uses the existing Hor+ camera. Controls fill the height and stretch to
// 'MenuUiMaxAspect', or to the full screen when 'MenuUiStretch = screen'. Background
// art is zoomed uniformly to cover the sides.

#include <memory>

#include <safetyhook.hpp>

#include "../../core/config.h"
#include "../../core/hook_util.h"

namespace nfs5
{
    struct MenuUiLayout
    {
        bool m_Active = false;
        int m_ScreenWidth = 0;
        int m_ScreenHeight = 0;
        float m_ScaleX = 1.0f;
        float m_ScaleY = 1.0f;
        float m_OriginX = 0.0f;
        float m_OriginY = 0.0f;
        float m_BackScale = 1.0f;
        float m_BackOriginX = 0.0f;
        float m_BackOriginY = 0.0f;
    };

    class MenuWidescreen
    {
    private:

        WidescreenSettings m_Settings;
        std::unique_ptr<safetyhook::InlineHook> m_MouseHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeHook;
        std::unique_ptr<safetyhook::InlineHook> m_BootTileHook;
        std::unique_ptr<safetyhook::InlineHook> m_WindowHook;
        std::unique_ptr<safetyhook::InlineHook> m_FrontEndPaintHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeNodeHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeFlushHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeDepthHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeStateHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeDrawHook;
        std::unique_ptr<safetyhook::InlineHook> m_ShapeBatchHook;
        std::unique_ptr<safetyhook::InlineHook> m_BackgroundDrawHook;
        void * m_BackgroundDrawTarget = nullptr;
        std::unique_ptr<safetyhook::MidHook> m_BackgroundPaintHook;
        std::unique_ptr<safetyhook::MidHook> m_BackgroundPaintEndHook;
        bool m_Installed = false;
        bool m_DrawHooks = false;

        void * m_DrawQuad = nullptr;
        void * m_DrawSprite = nullptr;
        void * m_DrawTri = nullptr;
        void * m_DrawTriMesh = nullptr;
        void * m_DrawQuadMesh = nullptr;
        void * m_DrawSpriteMesh = nullptr;
        void * m_DrawTriStripIndexed = nullptr;
        void * m_DrawTriStripPlain = nullptr;
        void * m_DrawTriFanIndexed = nullptr;
        void * m_DrawTriFanPlain = nullptr;
        void * m_DrawLine = nullptr;
        void * m_Clip = nullptr;

        MenuWidescreen() = default;

        void OnDriverLoaded(
            HMODULE module
        );

        void RestoreDrawHooks();

        void EnsureBackgroundDrawHook();

        static int __cdecl MousePollHook(
            int selector
        );

        static void __cdecl ShapeBlitHook(
            const std::uint8_t * shape,
            std::int32_t x,
            std::int32_t y
        );

        static void __cdecl BootTileHook(
            const void * shape,
            std::int32_t x,
            std::int32_t y,
            std::int32_t width,
            std::int32_t height
        );

        static void __fastcall WindowDrawHook(
            void * self,
            void * edx,
            void * paint
        );

        static void __fastcall FrontEndPaintHook(
            void * self,
            void * edx
        );

        static void __fastcall BackgroundWindowDrawHook(
            void * self,
            void * edx,
            void * paint
        );

        static void * __fastcall ShapeNodeHook(
            void * self,
            void * edx,
            void * record
        );

        static void __cdecl ShapeFlushHook();

        static void __fastcall ShapeDepthHook(
            void * self,
            void * edx,
            std::uint32_t depth
        );

        static void __fastcall ShapeStateHook(
            void * self,
            void * edx,
            std::uint32_t state
        );

        static void __fastcall ShapeDrawHook(
            void * self,
            void * edx,
            std::uint32_t x,
            std::uint32_t y,
            std::uint32_t extra
        );

        static void __fastcall ShapeBatchHook(
            void * self,
            void * edx,
            void * batch,
            int mode,
            int count
        );

        static void BackgroundPaintHook(
            safetyhook::Context & context
        );

        static void BackgroundPaintEndHook(
            safetyhook::Context & context
        );

        static void __stdcall DrawQuadHook(
            const void * a,
            const void * b,
            const void * c,
            const void * d
        );

        static void __stdcall DrawSpriteHook(
            const void * first,
            const void * second
        );

        static void __stdcall DrawTriHook(
            const void * a,
            const void * b,
            const void * c
        );

        static void __stdcall DrawTriMeshHook(
            int count,
            const void * vertices,
            const int * indices
        );

        static void __stdcall DrawQuadMeshHook(
            int count,
            const void * vertices,
            const int * indices
        );

        static void __stdcall DrawSpriteMeshHook(
            int count,
            const void * vertices,
            const int * indices
        );

        static void __stdcall DrawTriStripIndexedHook(
            int count,
            const void * vertices,
            const int * indices
        );

        static void __stdcall DrawTriStripPlainHook(
            int count,
            const void * vertices
        );

        static void __stdcall DrawTriFanIndexedHook(
            int count,
            const void * vertices,
            const int * indices
        );

        static void __stdcall DrawTriFanPlainHook(
            int count,
            const void * vertices
        );

        static void __stdcall DrawLineHook(
            const void * a,
            const void * b
        );

        static int __stdcall ClipHook(
            int x0,
            int y0,
            int x1,
            int y1
        );

    public:

        MenuWidescreen( const MenuWidescreen & ) = delete;
        MenuWidescreen & operator=( const MenuWidescreen & ) = delete;

        static MenuWidescreen & GetInstance();

        bool Install(
            const WidescreenSettings & settings
        );

        void Uninstall();

        // Layout of the 640x480 controls on the live front end. Inactive when menus stay 640x480.
        [[nodiscard]] MenuUiLayout CurrentLayout() const;
    };
}
