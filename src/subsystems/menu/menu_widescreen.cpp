#include "menu_widescreen.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "../../core/log.h"
#include "../../game/addresses.h"
#include "../../game/thrash.h"

#include "../widescreen/widescreen.h"

namespace nfs5
{
    namespace
    {
        constexpr float DESIGN_WIDTH = 640.0f;
        constexpr float DESIGN_HEIGHT = 480.0f;
        constexpr float BASE_ASPECT = 4.0f / 3.0f;
        constexpr float DESIGN_MARGIN = 80.0f;

        using DrawQuadFn = void( __stdcall * )(const void *, const void *, const void *, const void *);
        using DrawSpriteFn = void( __stdcall * )(const void *, const void *);
        using DrawTriFn = void( __stdcall * )(const void *, const void *, const void *);
        using DrawMeshFn = void( __stdcall * )(int, const void *, const int *);
        using DrawStripPlainFn = void( __stdcall * )(int, const void *);
        using DrawLineFn = void( __stdcall * )(const void *, const void *);
        using ClipFn = int( __stdcall * )(int, int, int, int);
        using GetStateFn = std::intptr_t( __stdcall * )(std::uint32_t);

        constexpr std::uint32_t STATE_SPRITE_STRIDE = 0x1E;
        HMODULE s_Driver = nullptr;

        void * FindExport(
            HMODULE module,
            const char * decorated,
            const char * plain
        );

        std::uint32_t VertexStride()
        {
            GetStateFn get_state = nullptr;

            if (s_Driver != nullptr)
            {
                get_state = reinterpret_cast<GetStateFn>( FindExport( s_Driver, "_THRASH_getstate@4", "THRASH_getstate" ) );
            }

            if (get_state != nullptr)
            {
                const std::intptr_t stride = get_state( STATE_SPRITE_STRIDE );

                if (stride >= 32 && stride <= 64)
                    return static_cast<std::uint32_t>( stride );
            }

            return 32;
        }

        // 2D menu vertices are submitted with rhw 1 and coordinates in the 640x480 canvas.
        // The 3D room is projected into the live screen, so its vertices leave that canvas.
        bool MenuVertex(
            const std::uint8_t * vertex
        )
        {
            float x = 0.0f;
            float y = 0.0f;
            float rhw = 0.0f;
            std::memcpy( &x, vertex, sizeof( x ) );
            std::memcpy( &y, vertex + 4, sizeof( y ) );
            std::memcpy( &rhw, vertex + 12, sizeof( rhw ) );

            return std::fabs( rhw - 1.0f ) < 0.02f
                && x >= -DESIGN_MARGIN && x <= DESIGN_WIDTH + DESIGN_MARGIN
                && y >= -DESIGN_MARGIN && y <= DESIGN_HEIGHT + DESIGN_MARGIN;
        }

        void MapPoint(
            const MenuUiLayout & layout,
            float & x,
            float & y
        )
        {
            x = layout.m_OriginX + x * layout.m_Scale;
            y = layout.m_OriginY + y * layout.m_Scale;
        }

        void MapVertex(
            std::uint8_t * vertex,
            const MenuUiLayout & layout
        )
        {
            if (!MenuVertex( vertex ))
                return;

            float x = 0.0f;
            float y = 0.0f;
            std::memcpy( &x, vertex, sizeof( x ) );
            std::memcpy( &y, vertex + 4, sizeof( y ) );
            MapPoint( layout, x, y );
            std::memcpy( vertex, &x, sizeof( x ) );
            std::memcpy( vertex + 4, &y, sizeof( y ) );
        }

        bool PrimitiveIsMenu(
            const std::uint8_t * const * corners,
            int count
        )
        {
            for (int i = 0; i < count; ++i)
            {
                if (corners[i] == nullptr || !MenuVertex( corners[i] ))
                    return false;
            }

            return count > 0;
        }

        void * FindExport(
            HMODULE module,
            const char * decorated,
            const char * plain
        )
        {
            if (void * found = reinterpret_cast<void *>(::GetProcAddress( module, decorated )))
                return found;

            return reinterpret_cast<void *>(::GetProcAddress( module, plain ));
        }

        // The game keeps the driver entry points in a table filled by 'THRASH_opendll'.
        // 'drawspritemesh' is at 0x006BD910 and 'drawtri' is at 0x006BD928, before the later slots.
        void * * FindSlot(
            void * target
        )
        {
            if (target == nullptr)
                return nullptr;

            const auto start = game::var::THRASH_TABLE.Get();
            const auto end = game::var::THRASH_TABLE_END.Get();
            auto * table = reinterpret_cast<void * *>( start );
            const int count = static_cast<int>( (end - start) / sizeof( void * ) ) + 1;

            for (int i = 0; i < count; ++i)
            {
                if (table[i] == target)
                    return &table[i];
            }

            return nullptr;
        }

        bool ReplaceSlot(
            void * original,
            void * hook,
            void *& saved
        )
        {
            void * * slot = FindSlot( original );

            if (slot == nullptr)
                return false;

            saved = *slot;
            hook::Ref<void *>( reinterpret_cast<std::uintptr_t>( slot ) ) = hook;
            return true;
        }
    }

    MenuWidescreen & MenuWidescreen::GetInstance()
    {
        static MenuWidescreen instance;
        return instance;
    }

    MenuUiLayout MenuWidescreen::CurrentLayout() const
    {
        MenuUiLayout layout;

        if (!m_Installed || !m_Settings.m_WidescreenMenus || !Widescreen::GetInstance().MenuSurfaceActive())
            return layout;

        if (hook::Ref<std::uint32_t>( game::menu::FRONT_END ) == 0)
            return layout;

        const int width = hook::Ref<int>( game::var::SCREEN_WIDTH );
        const int height = hook::Ref<int>( game::var::SCREEN_HEIGHT );

        if (width < 640 || height < 480 || (width == 640 && height == 480))
            return layout;

        const float aspect = static_cast<float>( width ) / static_cast<float>( height );
        float scale = aspect >= BASE_ASPECT
            ? static_cast<float>( height ) / DESIGN_HEIGHT
            : static_cast<float>( width ) / DESIGN_WIDTH;

        // Keep the vertical field on wide screens and the horizontal field on tall ones,
        // then shrink uniformly if that canvas would pass the configured UI width.
        float ui_width = DESIGN_WIDTH * scale;
        const float max_width = std::min( static_cast<float>( width ), static_cast<float>( height ) * m_Settings.m_MenuUiMaxAspect );

        if (ui_width > max_width && max_width > 0.0f)
        {
            scale = max_width / DESIGN_WIDTH;
            ui_width = max_width;
        }

        const float ui_height = DESIGN_HEIGHT * scale;

        layout.m_Active = true;
        layout.m_ScreenWidth = width;
        layout.m_ScreenHeight = height;
        layout.m_Scale = scale;
        layout.m_OriginX = (static_cast<float>( width ) - ui_width) * 0.5f;
        layout.m_OriginY = (static_cast<float>( height ) - ui_height) * 0.5f;
        return layout;
    }

    int __cdecl MenuWidescreen::MousePollHook(
        int selector
    )
    {
        MenuWidescreen & self = GetInstance();
        const int result = self.m_MouseHook->ccall<int>( selector );
        const MenuUiLayout layout = self.CurrentLayout();

        if (!layout.m_Active || layout.m_Scale <= 0.0f)
            return result;

        auto & mouse_x = hook::Ref<int>( game::menu::MOUSE_X );
        auto & mouse_y = hook::Ref<int>( game::menu::MOUSE_Y );

        // The poll writes display pixels. Controls stay in the 640x480 canvas, so the
        // pointer is mapped back into that canvas for hit tests and cursor drawing.
        mouse_x = static_cast<int>( std::lround( (static_cast<float>( mouse_x ) - layout.m_OriginX) / layout.m_Scale ) );
        mouse_y = static_cast<int>( std::lround( (static_cast<float>( mouse_y ) - layout.m_OriginY) / layout.m_Scale ) );
        return result;
    }

    void __stdcall MenuWidescreen::DrawQuadHook(
        const void * a,
        const void * b,
        const void * c,
        const void * d
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawQuadFn>( self.m_DrawQuad );
        const MenuUiLayout layout = self.CurrentLayout();
        const std::uint8_t * corners[4] = {
            static_cast<const std::uint8_t *>( a ),
            static_cast<const std::uint8_t *>( b ),
            static_cast<const std::uint8_t *>( c ),
            static_cast<const std::uint8_t *>( d )
        };

        if (!layout.m_Active || !PrimitiveIsMenu( corners, 4 ))
        {
            original( a, b, c, d );
            return;
        }

        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped[4][64];

        for (int i = 0; i < 4; ++i)
        {
            std::memcpy( mapped[i], corners[i], stride );
            MapVertex( mapped[i], layout );
        }

        original( mapped[0], mapped[1], mapped[2], mapped[3] );
    }

    void __stdcall MenuWidescreen::DrawSpriteHook(
        const void * first,
        const void * second
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawSpriteFn>( self.m_DrawSprite );
        const MenuUiLayout layout = self.CurrentLayout();
        const auto * a = static_cast<const std::uint8_t *>( first );
        const auto * b = static_cast<const std::uint8_t *>( second );

        if (!layout.m_Active || a == nullptr || b == nullptr || !MenuVertex( a ) || !MenuVertex( b ))
        {
            original( first, second );
            return;
        }

        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped_a[64];
        std::uint8_t mapped_b[64];
        std::memcpy( mapped_a, a, stride );
        std::memcpy( mapped_b, b, stride );
        MapVertex( mapped_a, layout );
        MapVertex( mapped_b, layout );
        original( mapped_a, mapped_b );
    }

    void __stdcall MenuWidescreen::DrawTriHook(
        const void * a,
        const void * b,
        const void * c
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawTriFn>( self.m_DrawTri );
        const MenuUiLayout layout = self.CurrentLayout();
        const std::uint8_t * corners[3] = {
            static_cast<const std::uint8_t *>( a ),
            static_cast<const std::uint8_t *>( b ),
            static_cast<const std::uint8_t *>( c )
        };

        if (!layout.m_Active || !PrimitiveIsMenu( corners, 3 ))
        {
            original( a, b, c );
            return;
        }

        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped[3][64];

        for (int i = 0; i < 3; ++i)
        {
            std::memcpy( mapped[i], corners[i], stride );
            MapVertex( mapped[i], layout );
        }

        original( mapped[0], mapped[1], mapped[2] );
    }

    void __stdcall MenuWidescreen::DrawLineHook(
        const void * a,
        const void * b
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawLineFn>( self.m_DrawLine );
        const MenuUiLayout layout = self.CurrentLayout();
        const auto * pa = static_cast<const std::uint8_t *>( a );
        const auto * pb = static_cast<const std::uint8_t *>( b );

        if (!layout.m_Active || pa == nullptr || pb == nullptr || !MenuVertex( pa ) || !MenuVertex( pb ))
        {
            original( a, b );
            return;
        }

        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped_a[64];
        std::uint8_t mapped_b[64];
        std::memcpy( mapped_a, pa, stride );
        std::memcpy( mapped_b, pb, stride );
        MapVertex( mapped_a, layout );
        MapVertex( mapped_b, layout );
        original( mapped_a, mapped_b );
    }

    namespace
    {
        void DrawMappedMesh(
            DrawMeshFn original,
            int count,
            const void * vertices,
            const int * indices,
            int index_count
        )
        {
            const MenuUiLayout layout = MenuWidescreen::GetInstance().CurrentLayout();

            if (!layout.m_Active || vertices == nullptr || count <= 0)
            {
                original( count, vertices, indices );
                return;
            }

            const std::uint32_t stride = VertexStride();
            const auto * source = static_cast<const std::uint8_t *>( vertices );
            int highest = index_count - 1;

            if (indices != nullptr)
            {
                highest = 0;

                for (int i = 0; i < index_count; ++i)
                    highest = std::max( highest, indices[i] );
            }

            if (highest < 0 || highest > 20000)
            {
                original( count, vertices, indices );
                return;
            }

            std::vector<std::uint8_t> mapped( static_cast<std::size_t>( highest + 1 ) * stride );
            std::memcpy( mapped.data(), source, mapped.size() );

            bool any = false;
            bool all = true;

            for (int i = 0; i <= highest; ++i)
            {
                std::uint8_t * vertex = mapped.data() + static_cast<std::size_t>( i ) * stride;

                if (MenuVertex( vertex ))
                {
                    MapVertex( vertex, layout );
                    any = true;
                }
                else
                {
                    all = false;
                }
            }

            // A mixed mesh is left alone so a 3D room batch is not pulled into the UI band.
            if (!any || !all)
            {
                original( count, vertices, indices );
                return;
            }

            original( count, mapped.data(), indices );
        }
    }

    void __stdcall MenuWidescreen::DrawTriMeshHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawTriMesh ), count, vertices, indices, count * 3 );
    }

    void __stdcall MenuWidescreen::DrawQuadMeshHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawQuadMesh ), count, vertices, indices, count * 4 );
    }

    void __stdcall MenuWidescreen::DrawSpriteMeshHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawSpriteMesh ), count, vertices, indices, count * 2 );
    }

    void __stdcall MenuWidescreen::DrawTriStripIndexedHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawTriStripIndexed ), count, vertices, indices, count + 2 );
    }

    void __stdcall MenuWidescreen::DrawTriFanIndexedHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawTriFanIndexed ), count, vertices, indices, count + 2 );
    }

    void __stdcall MenuWidescreen::DrawTriStripPlainHook(
        int count,
        const void * vertices
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawStripPlainFn>( self.m_DrawTriStripPlain );
        const MenuUiLayout layout = self.CurrentLayout();

        if (!layout.m_Active || vertices == nullptr || count <= 0)
        {
            original( count, vertices );
            return;
        }

        const std::uint32_t stride = VertexStride();
        const int points = count + 2;
        std::vector<std::uint8_t> mapped( static_cast<std::size_t>( points ) * stride );
        std::memcpy( mapped.data(), vertices, mapped.size() );

        for (int i = 0; i < points; ++i)
        {
            std::uint8_t * vertex = mapped.data() + static_cast<std::size_t>( i ) * stride;

            if (!MenuVertex( vertex ))
            {
                original( count, vertices );
                return;
            }

            MapVertex( vertex, layout );
        }

        original( count, mapped.data() );
    }

    void __stdcall MenuWidescreen::DrawTriFanPlainHook(
        int count,
        const void * vertices
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<DrawStripPlainFn>( self.m_DrawTriFanPlain );
        const MenuUiLayout layout = self.CurrentLayout();

        if (!layout.m_Active || vertices == nullptr || count <= 0)
        {
            original( count, vertices );
            return;
        }

        const std::uint32_t stride = VertexStride();
        const int points = count + 2;
        std::vector<std::uint8_t> mapped( static_cast<std::size_t>( points ) * stride );
        std::memcpy( mapped.data(), vertices, mapped.size() );

        for (int i = 0; i < points; ++i)
        {
            std::uint8_t * vertex = mapped.data() + static_cast<std::size_t>( i ) * stride;

            if (!MenuVertex( vertex ))
            {
                original( count, vertices );
                return;
            }

            MapVertex( vertex, layout );
        }

        original( count, mapped.data() );
    }

    int __stdcall MenuWidescreen::ClipHook(
        int x0,
        int y0,
        int x1,
        int y1
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto original = reinterpret_cast<ClipFn>( self.m_Clip );
        const MenuUiLayout layout = self.CurrentLayout();

        const bool design_clip = x0 >= -static_cast<int>( DESIGN_MARGIN ) && y0 >= -static_cast<int>( DESIGN_MARGIN )
            && x1 <= static_cast<int>( DESIGN_WIDTH + DESIGN_MARGIN ) && y1 <= static_cast<int>( DESIGN_HEIGHT + DESIGN_MARGIN )
            && (x1 - x0) < static_cast<int>( DESIGN_WIDTH + DESIGN_MARGIN * 2.0f );

        if (layout.m_Active && design_clip && layout.m_ScreenWidth > 640)
        {
            float left = static_cast<float>( x0 );
            float top = static_cast<float>( y0 );
            float right = static_cast<float>( x1 );
            float bottom = static_cast<float>( y1 );
            MapPoint( layout, left, top );
            MapPoint( layout, right, bottom );
            return original( static_cast<int>( std::lround( left ) ), static_cast<int>( std::lround( top ) ),
                static_cast<int>( std::lround( right ) ), static_cast<int>( std::lround( bottom ) ) );
        }

        return original( x0, y0, x1, y1 );
    }

    void MenuWidescreen::OnDriverLoaded(
        HMODULE module
    )
    {
        if (module == nullptr || !m_Settings.m_WidescreenMenus)
            return;

        s_Driver = module;
        RestoreDrawHooks();

        const auto bind = [&] ( const char * decorated, const char * plain, void * hook, void *& saved )
        {
            void * original = FindExport( module, decorated, plain );
            return ReplaceSlot( original, hook, saved );
        };

        // This EXE has no '_THRASH_drawtristrip@8' or '_THRASH_drawtrifan@8'. Look up only
        // the decorated name so a missing export is not replaced by the '@12' entry.
        const auto bind_optional = [&] ( const char * decorated, void * hook, void *& saved )
        {
            void * original = reinterpret_cast<void *>( ::GetProcAddress( module, decorated ) );

            if (original == nullptr)
            {
                LOG_INFO( "Optional THRASH export {} is not present", decorated );
                return;
            }

            if (!ReplaceSlot( original, hook, saved ))
                LOG_INFO( "Optional THRASH export {} is not in the driver table", decorated );
        };

        bool ok = true;
        ok &= bind( "_THRASH_drawquad@16", "THRASH_drawquad", reinterpret_cast<void *>( &DrawQuadHook ), m_DrawQuad );
        ok &= bind( "_THRASH_drawsprite@8", "THRASH_drawsprite", reinterpret_cast<void *>( &DrawSpriteHook ), m_DrawSprite );
        ok &= bind( "_THRASH_drawtri@12", "THRASH_drawtri", reinterpret_cast<void *>( &DrawTriHook ), m_DrawTri );
        ok &= bind( "_THRASH_drawtrimesh@12", "THRASH_drawtrimesh", reinterpret_cast<void *>( &DrawTriMeshHook ), m_DrawTriMesh );
        ok &= bind( "_THRASH_drawquadmesh@12", "THRASH_drawquadmesh", reinterpret_cast<void *>( &DrawQuadMeshHook ), m_DrawQuadMesh );
        ok &= bind( "_THRASH_drawspritemesh@12", "THRASH_drawspritemesh", reinterpret_cast<void *>( &DrawSpriteMeshHook ), m_DrawSpriteMesh );
        ok &= bind( "_THRASH_drawtristrip@12", "THRASH_drawtristrip", reinterpret_cast<void *>( &DrawTriStripIndexedHook ), m_DrawTriStripIndexed );
        bind_optional( "_THRASH_drawtristrip@8", reinterpret_cast<void *>( &DrawTriStripPlainHook ), m_DrawTriStripPlain );
        ok &= bind( "_THRASH_drawtrifan@12", "THRASH_drawtrifan", reinterpret_cast<void *>( &DrawTriFanIndexedHook ), m_DrawTriFanIndexed );
        bind_optional( "_THRASH_drawtrifan@8", reinterpret_cast<void *>( &DrawTriFanPlainHook ), m_DrawTriFanPlain );
        ok &= bind( "_THRASH_drawline@8", "THRASH_drawline", reinterpret_cast<void *>( &DrawLineHook ), m_DrawLine );
        ok &= bind( "_THRASH_clip@16", "THRASH_clip", reinterpret_cast<void *>( &ClipHook ), m_Clip );

        m_DrawHooks = ok;

        if (ok)
            LOG_INFO( "Widescreen menu draw hooks installed" );
        else
            LOG_ERROR( "Widescreen menu draw hooks incomplete, some menu art may stay in the 640x480 corner" );
    }

    void MenuWidescreen::RestoreDrawHooks()
    {
        const auto put_back = [] ( void * hook, void * original )
        {
            if (hook == nullptr || original == nullptr)
                return;

            if (void * * slot = FindSlot( hook ))
                *slot = original;
        };

        put_back( reinterpret_cast<void *>( &DrawQuadHook ), m_DrawQuad );
        put_back( reinterpret_cast<void *>( &DrawSpriteHook ), m_DrawSprite );
        put_back( reinterpret_cast<void *>( &DrawTriHook ), m_DrawTri );
        put_back( reinterpret_cast<void *>( &DrawTriMeshHook ), m_DrawTriMesh );
        put_back( reinterpret_cast<void *>( &DrawQuadMeshHook ), m_DrawQuadMesh );
        put_back( reinterpret_cast<void *>( &DrawSpriteMeshHook ), m_DrawSpriteMesh );
        put_back( reinterpret_cast<void *>( &DrawTriStripIndexedHook ), m_DrawTriStripIndexed );
        put_back( reinterpret_cast<void *>( &DrawTriStripPlainHook ), m_DrawTriStripPlain );
        put_back( reinterpret_cast<void *>( &DrawTriFanIndexedHook ), m_DrawTriFanIndexed );
        put_back( reinterpret_cast<void *>( &DrawTriFanPlainHook ), m_DrawTriFanPlain );
        put_back( reinterpret_cast<void *>( &DrawLineHook ), m_DrawLine );
        put_back( reinterpret_cast<void *>( &ClipHook ), m_Clip );
        m_DrawHooks = false;
    }

    bool MenuWidescreen::Install(
        const WidescreenSettings & settings
    )
    {
        if (m_Installed)
            return true;

        m_Settings = settings;

        if (!settings.m_Enabled || !settings.m_WidescreenMenus)
        {
            LOG_INFO( "Widescreen menus disabled by config" );
            return true;
        }

        m_MouseHook = hook::CreateInline( "MenuMousePoll", game::menu::MOUSE_POLL.m_Address, game::menu::MOUSE_POLL.m_Signature,
            reinterpret_cast<void *>( &MousePollHook ) );

        if (!m_MouseHook)
        {
            LOG_ERROR( "Menu mouse poll does not match, widescreen menu hit tests stay in screen pixels" );
            return false;
        }

        game::ThrashDriver::GetInstance().AddLoadListener( [this] ( HMODULE module )
        {
            OnDriverLoaded( module );
        } );

        if (HMODULE loaded = game::ThrashDriver::GetInstance().GetModule())
            OnDriverLoaded( loaded );

        m_Installed = true;
        LOG_INFO( "Widescreen menus installed, UI max aspect {:.4f}, menu FOV multiplier {:.3f}",
            settings.m_MenuUiMaxAspect, settings.m_MenuFovMultiplier );
        return true;
    }

    void MenuWidescreen::Uninstall()
    {
        RestoreDrawHooks();
        m_MouseHook.reset();
        m_Installed = false;
    }
}
