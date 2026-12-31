#include "menu_widescreen.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined( _MSC_VER )
#include <intrin.h>
#define NFS5_RETURN_ADDRESS() reinterpret_cast< std::uintptr_t >( _ReturnAddress() )
#else
#define NFS5_RETURN_ADDRESS() reinterpret_cast< std::uintptr_t >( __builtin_return_address( 0 ) )
#endif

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

        void ReadPoint(
            const std::uint8_t * vertex,
            float & x,
            float & y
        )
        {
            std::memcpy( &x, vertex, sizeof( x ) );
            std::memcpy( &y, vertex + 4, sizeof( y ) );
        }

        void MapPoint(
            const MenuUiLayout & layout,
            float & x,
            float & y,
            bool background
        )
        {
            if (background)
            {
                x = layout.m_BackOriginX + x * layout.m_BackScale;
                y = layout.m_BackOriginY + y * layout.m_BackScale;
                return;
            }

            x = layout.m_OriginX + x * layout.m_ScaleX;
            y = layout.m_OriginY + y * layout.m_ScaleY;
        }

        void MapVertex(
            std::uint8_t * vertex,
            const MenuUiLayout & layout,
            bool background
        )
        {
            if (!MenuVertex( vertex ))
                return;

            float x = 0.0f;
            float y = 0.0f;
            ReadPoint( vertex, x, y );
            MapPoint( layout, x, y, background );
            std::memcpy( vertex, &x, sizeof( x ) );
            std::memcpy( vertex + 4, &y, sizeof( y ) );
        }

        // Set while the front-end background window is painting. Every tile of that
        // window keeps its place and shares one cover transform. The bottom bar and
        // the screen controls are painted afterwards and stay on the UI canvas.
        bool s_BackgroundPaint = false;
        int s_BackgroundDrawDepth = 0;

        void * BackgroundWindow()
        {
            auto * front_end = hook::Ref<std::uint8_t *>( game::menu::FRONT_END );

            if (front_end == nullptr)
                return nullptr;

            return *reinterpret_cast<void * *>( front_end + game::menu::FRONT_END_BACKGROUND );
        }

        // Serials of shapes queued while the background window paints. The flush submits
        // them later, after the paint markers have already been cleared.
        std::vector<std::uint32_t> s_BackgroundSerials;
        std::vector<std::uint8_t> s_BackgroundBatches;
        std::size_t s_BackgroundBatchIndex = 0;
        bool s_BackgroundSubmit = false;
        int s_FlushDepth = 0;

        bool Readable(
            const void * address,
            std::size_t size
        )
        {
            if (address == nullptr || size == 0)
                return false;

            MEMORY_BASIC_INFORMATION info = {};

            if (::VirtualQuery( address, &info, sizeof( info ) ) == 0)
                return false;

            if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0)
                return false;

            const auto start = reinterpret_cast<std::uintptr_t>( address );
            const auto region_end = reinterpret_cast<std::uintptr_t>( info.BaseAddress ) + info.RegionSize;
            return start + size <= region_end;
        }

        bool BackgroundSerial(
            std::uint32_t serial
        )
        {
            for (std::uint32_t tagged : s_BackgroundSerials)
            {
                if (tagged == serial)
                    return true;
            }

            return false;
        }

        void TagBackgroundSerial(
            std::uint32_t serial
        )
        {
            if (!BackgroundSerial( serial ))
                s_BackgroundSerials.push_back( serial );
        }

        std::uint8_t * QueueNode(
            std::uint8_t * node
        )
        {
            if (!Readable( node, 0x34 ))
                return nullptr;

            return node;
        }

        std::uint8_t * NextQueueNode(
            std::uint8_t * node
        )
        {
            node = QueueNode( node );

            if (node == nullptr)
                return nullptr;

            auto * right = *reinterpret_cast<std::uint8_t * *>( node + 0x0C );

            if (right != nullptr)
            {
                node = QueueNode( right );

                for (int step = 0; node != nullptr && step < 4096; ++step)
                {
                    auto * left = *reinterpret_cast<std::uint8_t * *>( node + 0x08 );

                    if (left == nullptr)
                        return node;

                    node = QueueNode( left );
                }

                return nullptr;
            }

            auto * parent = QueueNode( *reinterpret_cast<std::uint8_t * *>( node + 0x04 ) );

            for (int step = 0; parent != nullptr && step < 4096; ++step)
            {
                auto * parent_right = *reinterpret_cast<std::uint8_t * *>( parent + 0x0C );

                if (node != parent_right)
                    break;

                node = parent;
                parent = QueueNode( *reinterpret_cast<std::uint8_t * *>( node + 0x04 ) );
            }

            if (parent == nullptr)
                return nullptr;

            auto * node_right = *reinterpret_cast<std::uint8_t * *>( node + 0x0C );
            return node_right == parent ? node : parent;
        }

        bool NodeTagged(
            std::uint8_t * node
        )
        {
            node = QueueNode( node );

            if (node == nullptr)
                return false;

            return BackgroundSerial( *reinterpret_cast<std::uint32_t *>( node + 0x14 ) );
        }

        // Same walk the flush uses, so each quad batch draw can be matched to the nodes it submits.
        void ClassifyBackgroundBatches()
        {
            s_BackgroundBatches.clear();
            s_BackgroundBatchIndex = 0;

            auto * queue = hook::Ref<std::uint8_t *>( game::menu::SHAPE_QUEUE );

            if (!Readable( queue, 8 ))
                return;

            const int count = *reinterpret_cast<int *>( queue + 4 );

            if (count <= 0)
                return;

            auto * head = QueueNode( *reinterpret_cast<std::uint8_t * *>( queue ) );

            if (head == nullptr)
                return;

            auto * node = QueueNode( *reinterpret_cast<std::uint8_t * *>( head + 0x08 ) );
            auto * batch = node;
            int batch_count = 0;

            for (int step = 0; node != nullptr && step < count + 2; ++step)
            {
                bool flush_batch = false;

                if (batch_count != 0)
                {
                    auto * current = QueueNode( node );
                    auto * start = QueueNode( batch );

                    if (current == nullptr || start == nullptr)
                        return;

                    if (*reinterpret_cast<std::uint32_t *>( current + 0x10 ) != *reinterpret_cast<std::uint32_t *>( start + 0x10 )
                        || *reinterpret_cast<std::uint32_t *>( current + 0x1C ) != *reinterpret_cast<std::uint32_t *>( start + 0x1C )
                        || current[0x18] != start[0x18])
                        flush_batch = true;
                }

                if (!flush_batch && batch_count == 0x32)
                    flush_batch = true;

                if (!flush_batch && node == head)
                    flush_batch = true;

                if (flush_batch)
                {
                    if (batch_count != 0)
                    {
                        auto * start = QueueNode( batch );

                        if (start != nullptr && *reinterpret_cast<std::uint32_t *>( start + 0x10 ) == 0)
                        {
                            bool all = true;
                            auto * walk = start;

                            for (int i = 0; i < batch_count && walk != nullptr; ++i)
                            {
                                if (!NodeTagged( walk ))
                                    all = false;

                                walk = NextQueueNode( walk );
                            }

                            s_BackgroundBatches.push_back( all ? 1 : 0 );
                        }
                    }

                    batch_count = 0;
                    batch = node;
                }

                if (node == head)
                    break;

                node = NextQueueNode( node );
                ++batch_count;
            }
        }

        std::uint8_t * FlushShapeNode(
            const void * first_stack_arg,
            std::uintptr_t expected_return,
            std::size_t node_from_arg
        )
        {
            if (first_stack_arg == nullptr)
                return nullptr;

            const auto * slot = static_cast<const std::uint8_t *>( first_stack_arg );
            const auto caller = *reinterpret_cast<const std::uintptr_t *>( slot - 4 );

            if (caller != expected_return)
                return nullptr;

            auto * node = *reinterpret_cast<std::uint8_t * const *>( slot + node_from_arg );
            return QueueNode( node );
        }

        void MarkShapeSubmit(
            std::uint8_t * node
        )
        {
            s_BackgroundSubmit = node != nullptr
                && *reinterpret_cast<std::uint32_t *>( node + 0x10 ) != 0
                && NodeTagged( node );
        }

        bool BackgroundPass()
        {
            return s_BackgroundPaint || s_BackgroundDrawDepth > 0 || s_BackgroundSubmit;
        }

        bool InGameImage(
            const void * address
        )
        {
            if (address == nullptr)
                return false;

            const auto base = reinterpret_cast<std::uintptr_t>( ::GetModuleHandleW( nullptr ) );
            const auto * dos = reinterpret_cast<const IMAGE_DOS_HEADER *>( base );
            const auto * nt = reinterpret_cast<const IMAGE_NT_HEADERS *>( base + dos->e_lfanew );
            const auto value = reinterpret_cast<std::uintptr_t>( address );
            return value >= base && value < base + nt->OptionalHeader.SizeOfImage;
        }

        bool BackgroundWindowOrChild(
            void * window
        )
        {
            void * background = BackgroundWindow();

            if (background == nullptr || window == nullptr)
                return false;

            for (int depth = 0; window != nullptr && depth < 16; ++depth)
            {
                if (window == background)
                    return true;

                window = *reinterpret_cast<void * *>( static_cast<std::uint8_t *>( window ) + game::menu::CONTROL_PARENT );
            }

            return false;
        }

        bool CoversDesignCanvas(
            int x0,
            int y0,
            int x1,
            int y1
        )
        {
            return x0 <= 0 && y0 <= 0
                && x1 >= static_cast<int>( DESIGN_WIDTH )
                && y1 >= static_cast<int>( DESIGN_HEIGHT );
        }

        bool BootTileReturn(
            std::uintptr_t caller
        )
        {
            switch (caller)
            {
            case 0x004DD7D4:
            case 0x004DD84E:
            case 0x004DD8C0:
            case 0x004DD92F:
            case 0x004DD9B0:
            case 0x004DDB01:
            case 0x004DDB42:
            case 0x004DDB89:
            case 0x004DDBD6:
            case 0x004DDC23:
                return true;
            default:
                return false;
            }
        }

        void BootScreenSize(
            int & width,
            int & height
        )
        {
            width = hook::Ref<int>( game::var::SCREEN_WIDTH );
            height = hook::Ref<int>( game::var::SCREEN_HEIGHT );
            const int display_width = hook::Ref<int>( game::hud::DISPLAY_WIDTH );
            const int display_height = hook::Ref<int>( game::hud::DISPLAY_HEIGHT );

            if (display_width > width)
                width = display_width;

            if (display_height > height)
                height = display_height;

            if (width <= 640 || height <= 480)
            {
                int menu_width = 0;
                int menu_height = 0;

                if (Widescreen::GetInstance().GetMenuResolution( menu_width, menu_height ))
                {
                    width = std::max( width, menu_width );
                    height = std::max( height, menu_height );
                }
            }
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

        // Fill the height so every control stays visible, then stretch horizontally to
        // 16:9 or to the live screen. A 4:3 display still uses the full width.
        const float ui_height = static_cast<float>( height );
        float ui_width = static_cast<float>( width );

        if (!m_Settings.m_MenuUiStretchScreen)
        {
            const float aspect_width = static_cast<float>( height ) * m_Settings.m_MenuUiMaxAspect;
            ui_width = std::min( static_cast<float>( width ), aspect_width );
        }

        layout.m_Active = true;
        layout.m_ScreenWidth = width;
        layout.m_ScreenHeight = height;
        layout.m_ScaleX = ui_width / DESIGN_WIDTH;
        layout.m_ScaleY = ui_height / DESIGN_HEIGHT;
        layout.m_OriginX = (static_cast<float>( width ) - ui_width) * 0.5f;
        layout.m_OriginY = 0.0f;
        layout.m_BackScale = std::max( static_cast<float>( width ) / DESIGN_WIDTH, static_cast<float>( height ) / DESIGN_HEIGHT );
        layout.m_BackOriginX = (static_cast<float>( width ) - DESIGN_WIDTH * layout.m_BackScale) * 0.5f;
        layout.m_BackOriginY = (static_cast<float>( height ) - DESIGN_HEIGHT * layout.m_BackScale) * 0.5f;
        return layout;
    }

    int __cdecl MenuWidescreen::MousePollHook(
        int selector
    )
    {
        MenuWidescreen & self = GetInstance();
        const int result = self.m_MouseHook->ccall<int>( selector );
        const MenuUiLayout layout = self.CurrentLayout();

        if (!layout.m_Active || layout.m_ScaleX <= 0.0f || layout.m_ScaleY <= 0.0f)
            return result;

        auto & mouse_x = hook::Ref<int>( game::menu::MOUSE_X );
        auto & mouse_y = hook::Ref<int>( game::menu::MOUSE_Y );

        // The poll writes display pixels. Controls stay in the 640x480 canvas, so the
        // pointer is mapped back into that canvas for hit tests and cursor drawing.
        mouse_x = static_cast<int>( std::lround( (static_cast<float>( mouse_x ) - layout.m_OriginX) / layout.m_ScaleX ) );
        mouse_y = static_cast<int>( std::lround( (static_cast<float>( mouse_y ) - layout.m_OriginY) / layout.m_ScaleY ) );
        return result;
    }

    namespace
    {
        constexpr std::size_t SHAPE_HEADER_SIZE = 16;

        struct ShapeField
        {
            std::uint32_t m_Shift;
            std::uint32_t m_Bits;
        };

        struct ShapeLayout
        {
            std::uint8_t m_Type;
            std::int32_t m_Bytes;
            ShapeField m_Fields[4];
            std::int32_t m_FieldCount;
        };

        constexpr ShapeLayout SHAPE_LAYOUTS[] =
        {
            { 0x78, 2, { { 11, 5 }, { 5, 6 }, { 0, 5 }, { 0, 0 } }, 3 },
            { 0x7E, 2, { { 15, 1 }, { 10, 5 }, { 5, 5 }, { 0, 5 } }, 4 },
            { 0x6D, 2, { { 12, 4 }, { 8, 4 }, { 4, 4 }, { 0, 4 } }, 4 },
            { 0x7D, 4, { { 24, 8 }, { 16, 8 }, { 8, 8 }, { 0, 8 } }, 4 },
        };

        const ShapeLayout * FindShapeLayout(
            std::uint8_t type
        )
        {
            for (const ShapeLayout & layout : SHAPE_LAYOUTS)
            {
                if (layout.m_Type == type)
                    return &layout;
            }

            return nullptr;
        }

        std::uint32_t LoadShapePixel(
            const std::uint8_t * pixel,
            std::int32_t bytes
        )
        {
            if (bytes == 2)
            {
                std::uint16_t value = 0;
                std::memcpy( &value, pixel, sizeof( value ) );
                return value;
            }

            std::uint32_t value = 0;
            std::memcpy( &value, pixel, sizeof( value ) );
            return value;
        }

        void StoreShapePixel(
            std::uint8_t * pixel,
            std::int32_t bytes,
            std::uint32_t value
        )
        {
            if (bytes == 2)
            {
                const auto narrow = static_cast<std::uint16_t>( value );
                std::memcpy( pixel, &narrow, sizeof( narrow ) );
                return;
            }

            std::memcpy( pixel, &value, sizeof( value ) );
        }

        std::uint32_t LerpShapePixel(
            const ShapeLayout & layout,
            std::uint32_t a,
            std::uint32_t b,
            std::uint32_t weight
        )
        {
            if (weight == 0 || a == b)
                return a;

            if (weight >= 256)
                return b;

            std::uint32_t result = 0;

            for (std::int32_t i = 0; i < layout.m_FieldCount; ++i)
            {
                const ShapeField & field = layout.m_Fields[i];
                const std::uint32_t mask = (1u << field.m_Bits) - 1u;
                const std::uint32_t channel_a = (a >> field.m_Shift) & mask;
                const std::uint32_t channel_b = (b >> field.m_Shift) & mask;
                const std::uint32_t channel = (channel_a * (256u - weight) + channel_b * weight + 128u) >> 8;
                result |= (channel & mask) << field.m_Shift;
            }

            return result;
        }

        std::vector<std::uint8_t> s_IntroShape;
        const std::uint8_t * s_IntroSource = nullptr;
        int s_IntroWidth = 0;
        int s_IntroHeight = 0;

        const std::uint8_t * ScaleIntroShape(
            const std::uint8_t * shape,
            int target_width,
            int target_height
        )
        {
            const std::uint8_t type = shape[0];
            const ShapeLayout * layout = FindShapeLayout( type );

            if (layout == nullptr)
                return nullptr;

            const auto * bits_table = hook::Ptr<const std::uint8_t>( game::hud::SHAPE_BITS_TABLE );
            const std::int32_t bits = bits_table[type & 0x7F];
            const std::int32_t bytes = (bits == 15 ? 16 : bits) / 8;

            if (bytes != layout->m_Bytes)
                return nullptr;

            const int source_width = *reinterpret_cast<const std::int16_t *>( shape + 4 );
            const int source_height = *reinterpret_cast<const std::int16_t *>( shape + 6 );

            if (source_width < 600 || source_height < 450 || target_width <= source_width || target_height <= source_height)
                return nullptr;

            if (s_IntroSource == shape && s_IntroWidth == target_width && s_IntroHeight == target_height && !s_IntroShape.empty())
                return s_IntroShape.data();

            s_IntroShape.assign( SHAPE_HEADER_SIZE + static_cast<std::size_t>( target_width ) * static_cast<std::size_t>( target_height ) * static_cast<std::size_t>( bytes ), 0 );
            std::memcpy( s_IntroShape.data(), shape, SHAPE_HEADER_SIZE );
            *reinterpret_cast<std::int16_t *>( s_IntroShape.data() + 4 ) = static_cast<std::int16_t>( target_width );
            *reinterpret_cast<std::int16_t *>( s_IntroShape.data() + 6 ) = static_cast<std::int16_t>( target_height );

            const std::uint8_t * source = shape + SHAPE_HEADER_SIZE;
            std::uint8_t * dest = s_IntroShape.data() + SHAPE_HEADER_SIZE;

            for (int y = 0; y < target_height; ++y)
            {
                const float source_y = (static_cast<float>( y ) + 0.5f) * static_cast<float>( source_height ) / static_cast<float>( target_height ) - 0.5f;
                const int y0 = std::clamp( static_cast<int>( std::floor( source_y ) ), 0, source_height - 1 );
                const int y1 = std::min( y0 + 1, source_height - 1 );
                const auto weight_y = static_cast<std::uint32_t>( std::lround( std::clamp( source_y - static_cast<float>( y0 ), 0.0f, 1.0f ) * 256.0f ) );

                for (int x = 0; x < target_width; ++x)
                {
                    const float source_x = (static_cast<float>( x ) + 0.5f) * static_cast<float>( source_width ) / static_cast<float>( target_width ) - 0.5f;
                    const int x0 = std::clamp( static_cast<int>( std::floor( source_x ) ), 0, source_width - 1 );
                    const int x1 = std::min( x0 + 1, source_width - 1 );
                    const auto weight_x = static_cast<std::uint32_t>( std::lround( std::clamp( source_x - static_cast<float>( x0 ), 0.0f, 1.0f ) * 256.0f ) );
                    const std::uint32_t p00 = LoadShapePixel( source + (y0 * source_width + x0) * bytes, bytes );
                    const std::uint32_t p10 = LoadShapePixel( source + (y0 * source_width + x1) * bytes, bytes );
                    const std::uint32_t p01 = LoadShapePixel( source + (y1 * source_width + x0) * bytes, bytes );
                    const std::uint32_t p11 = LoadShapePixel( source + (y1 * source_width + x1) * bytes, bytes );
                    const std::uint32_t top = LerpShapePixel( *layout, p00, p10, weight_x );
                    const std::uint32_t bottom = LerpShapePixel( *layout, p01, p11, weight_x );
                    StoreShapePixel( dest + (y * target_width + x) * bytes, bytes, LerpShapePixel( *layout, top, bottom, weight_y ) );
                }
            }

            s_IntroSource = shape;
            s_IntroWidth = target_width;
            s_IntroHeight = target_height;
            return s_IntroShape.data();
        }
    }

    void __cdecl MenuWidescreen::ShapeBlitHook(
        const std::uint8_t * shape,
        std::int32_t x,
        std::int32_t y
    )
    {
        MenuWidescreen & self = GetInstance();

        if (shape == nullptr || !self.m_Settings.m_WidescreenMenus)
        {
            self.m_ShapeHook->ccall< void >( shape, x, y );
            return;
        }

        // Menu pictures become design-space quads. Leave them at 640x480 so the
        // draw hooks can place the background and the controls. Scaling here first
        // would put those quads outside the menu canvas.
        if (self.CurrentLayout().m_Active)
        {
            self.m_ShapeHook->ccall< void >( shape, x, y );
            return;
        }

        const int screen_width = hook::Ref< int >( game::var::SCREEN_WIDTH );
        const int screen_height = hook::Ref< int >( game::var::SCREEN_HEIGHT );
        const int source_width = *reinterpret_cast<const std::int16_t *>( shape + 4 );
        const int source_height = *reinterpret_cast<const std::int16_t *>( shape + 6 );

        if (screen_width <= 640 || screen_height <= 480 || source_width < 600 || source_height < 450)
        {
            self.m_ShapeHook->ccall< void >( shape, x, y );
            return;
        }

        // Keep the 640x480 source and scale it uniformly to the live screen height.
        const float scale = static_cast<float>( screen_height ) / static_cast<float>( source_height );
        const int target_width = std::max( 1, static_cast<int>( std::lround( static_cast<float>( source_width ) * scale ) ) );
        const int target_height = screen_height;
        const std::uint8_t * scaled = ScaleIntroShape( shape, target_width, target_height );

        if (scaled == nullptr)
        {
            self.m_ShapeHook->ccall< void >( shape, x, y );
            return;
        }

        self.m_ShapeHook->ccall< void >( scaled, (screen_width - target_width) / 2, (screen_height - target_height) / 2 );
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
        self.EnsureBackgroundDrawHook();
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

        const bool background = BackgroundPass();
        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped[4][64];

        for (int i = 0; i < 4; ++i)
        {
            std::memcpy( mapped[i], corners[i], stride );
            MapVertex( mapped[i], layout, background );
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
        self.EnsureBackgroundDrawHook();
        const auto * a = static_cast<const std::uint8_t *>( first );
        const auto * b = static_cast<const std::uint8_t *>( second );

        if (!layout.m_Active || a == nullptr || b == nullptr || !MenuVertex( a ) || !MenuVertex( b ))
        {
            original( first, second );
            return;
        }

        const bool background = BackgroundPass();
        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped_a[64];
        std::uint8_t mapped_b[64];
        std::memcpy( mapped_a, a, stride );
        std::memcpy( mapped_b, b, stride );
        MapVertex( mapped_a, layout, background );
        MapVertex( mapped_b, layout, background );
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
        self.EnsureBackgroundDrawHook();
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

        const bool background = BackgroundPass();
        const std::uint32_t stride = VertexStride();
        std::uint8_t mapped[3][64];

        for (int i = 0; i < 3; ++i)
        {
            std::memcpy( mapped[i], corners[i], stride );
            MapVertex( mapped[i], layout, background );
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
        self.EnsureBackgroundDrawHook();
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
        const bool background = BackgroundPass();
        MapVertex( mapped_a, layout, background );
        MapVertex( mapped_b, layout, background );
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
                const std::uint8_t * vertex = mapped.data() + static_cast<std::size_t>( i ) * stride;

                if (!MenuVertex( vertex ))
                {
                    all = false;
                    continue;
                }

                any = true;
            }

            const bool background = any && all && BackgroundPass();

            for (int i = 0; i <= highest; ++i)
            {
                std::uint8_t * vertex = mapped.data() + static_cast<std::size_t>( i ) * stride;

                if (MenuVertex( vertex ))
                    MapVertex( vertex, layout, background );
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
        GetInstance().EnsureBackgroundDrawHook();
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawTriMesh ), count, vertices, indices, count * 3 );
    }

    void __stdcall MenuWidescreen::DrawQuadMeshHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        GetInstance().EnsureBackgroundDrawHook();
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawQuadMesh ), count, vertices, indices, count * 4 );
    }

    void __stdcall MenuWidescreen::DrawSpriteMeshHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        GetInstance().EnsureBackgroundDrawHook();
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawSpriteMesh ), count, vertices, indices, count * 2 );
    }

    void __stdcall MenuWidescreen::DrawTriStripIndexedHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        GetInstance().EnsureBackgroundDrawHook();
        DrawMappedMesh( reinterpret_cast<DrawMeshFn>( GetInstance().m_DrawTriStripIndexed ), count, vertices, indices, count + 2 );
    }

    void __stdcall MenuWidescreen::DrawTriFanIndexedHook(
        int count,
        const void * vertices,
        const int * indices
    )
    {
        GetInstance().EnsureBackgroundDrawHook();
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
        self.EnsureBackgroundDrawHook();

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

            MapVertex( vertex, layout, BackgroundPass() );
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
        self.EnsureBackgroundDrawHook();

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

            MapVertex( vertex, layout, BackgroundPass() );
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
        self.EnsureBackgroundDrawHook();

        const bool design_clip = x0 >= -static_cast<int>( DESIGN_MARGIN ) && y0 >= -static_cast<int>( DESIGN_MARGIN )
            && x1 <= static_cast<int>( DESIGN_WIDTH + DESIGN_MARGIN ) && y1 <= static_cast<int>( DESIGN_HEIGHT + DESIGN_MARGIN )
            && (x1 - x0) < static_cast<int>( DESIGN_WIDTH + DESIGN_MARGIN * 2.0f );

        // A clip that covers the 640x480 canvas must open to the live screen. Mapping it with the
        // UI stretch would hold the zoomed background inside the 16:9 controls and leave the sides empty.
        if (layout.m_Active && CoversDesignCanvas( x0, y0, x1, y1 ))
            return original( 0, 0, layout.m_ScreenWidth, layout.m_ScreenHeight );

        if (layout.m_Active && design_clip && layout.m_ScreenWidth > 640)
        {
            float left = static_cast<float>( x0 );
            float top = static_cast<float>( y0 );
            float right = static_cast<float>( x1 );
            float bottom = static_cast<float>( y1 );
            const bool background = BackgroundPass();
            MapPoint( layout, left, top, background );
            MapPoint( layout, right, bottom, background );
            return original( static_cast<int>( std::lround( left ) ), static_cast<int>( std::lround( top ) ),
                static_cast<int>( std::lround( right ) ), static_cast<int>( std::lround( bottom ) ) );
        }

        return original( x0, y0, x1, y1 );
    }

    void __cdecl MenuWidescreen::BootTileHook(
        const void * shape,
        std::int32_t x,
        std::int32_t y,
        std::int32_t width,
        std::int32_t height
    )
    {
        MenuWidescreen & self = GetInstance();
        const auto caller = NFS5_RETURN_ADDRESS();

        int screen_width = 0;
        int screen_height = 0;
        BootScreenSize( screen_width, screen_height );

        if (shape == nullptr || !BootTileReturn( caller ) || screen_width <= 640 || screen_height <= 480
            || width == 0 || height == 0)
        {
            self.m_BootTileHook->ccall< void >( shape, x, y, width, height );
            return;
        }

        // The 45 loadscrn tiles assemble to 640x480. Scale that picture to the screen
        // height and center it. Shared edges use the same rounding so the tiles stay joined.
        const float scale = static_cast<float>( screen_height ) / DESIGN_HEIGHT;
        const float origin_x = (static_cast<float>( screen_width ) - DESIGN_WIDTH * scale) * 0.5f;
        const int left = static_cast<int>( std::lround( origin_x + static_cast<float>( x ) * scale ) );
        const int top = static_cast<int>( std::lround( static_cast<float>( y ) * scale ) );
        const int right = static_cast<int>( std::lround( origin_x + static_cast<float>( x + width ) * scale ) );
        const int bottom = static_cast<int>( std::lround( static_cast<float>( y + height ) * scale ) );
        const int mapped_width = right - left;
        const int mapped_height = bottom - top;

        if (mapped_width == 0 || mapped_height == 0)
        {
            self.m_BootTileHook->ccall< void >( shape, x, y, width, height );
            return;
        }

        auto & clip_right = hook::Ref<int>( game::menu::BLIT_CLIP_RIGHT );
        auto & clip_bottom = hook::Ref<int>( game::menu::BLIT_CLIP_BOTTOM );
        const int saved_right = clip_right;
        const int saved_bottom = clip_bottom;

        if (clip_right < screen_width)
            clip_right = screen_width;

        if (clip_bottom < screen_height)
            clip_bottom = screen_height;

        self.m_BootTileHook->ccall< void >( shape, left, top, mapped_width, mapped_height );
        clip_right = saved_right;
        clip_bottom = saved_bottom;
    }

    void __fastcall MenuWidescreen::WindowDrawHook(
        void * self,
        void *,
        void * paint
    )
    {
        MenuWidescreen & owner = GetInstance();
        owner.EnsureBackgroundDrawHook();
        const bool mine = BackgroundWindowOrChild( self );

        if (mine)
            ++s_BackgroundDrawDepth;

        owner.m_WindowHook->thiscall< void >( self, paint );

        if (mine)
            --s_BackgroundDrawDepth;
    }

    void __fastcall MenuWidescreen::FrontEndPaintHook(
        void * self,
        void *
    )
    {
        MenuWidescreen & owner = GetInstance();
        owner.EnsureBackgroundDrawHook();
        owner.m_FrontEndPaintHook->thiscall< void >( self );
    }

    void __fastcall MenuWidescreen::BackgroundWindowDrawHook(
        void * self,
        void *,
        void * paint
    )
    {
        MenuWidescreen & owner = GetInstance();
        const bool mine = BackgroundWindowOrChild( self );

        if (mine)
            ++s_BackgroundDrawDepth;

        owner.m_BackgroundDrawHook->thiscall< void >( self, paint );

        if (mine)
            --s_BackgroundDrawDepth;
    }

    void * __fastcall MenuWidescreen::ShapeNodeHook(
        void * self,
        void *,
        void * record
    )
    {
        MenuWidescreen & owner = GetInstance();
        void * node = owner.m_ShapeNodeHook->thiscall< void * >( self, record );

        // Only the menu shape queue uses this allocator for queued pictures and quads.
        if (BackgroundPass() && node != nullptr && self == hook::Ref<void *>( game::menu::SHAPE_QUEUE )
            && Readable( node, 0x18 ))
        {
            TagBackgroundSerial( *reinterpret_cast<std::uint32_t *>( static_cast<std::uint8_t *>( node ) + 0x14 ) );
        }

        return node;
    }

    void __cdecl MenuWidescreen::ShapeFlushHook()
    {
        MenuWidescreen & owner = GetInstance();

        if (s_FlushDepth == 0)
            ClassifyBackgroundBatches();

        ++s_FlushDepth;
        owner.m_ShapeFlushHook->ccall< void >();
        --s_FlushDepth;

        if (s_FlushDepth == 0)
        {
            s_BackgroundSubmit = false;
            s_BackgroundSerials.clear();
            s_BackgroundBatches.clear();
            s_BackgroundBatchIndex = 0;
        }
    }

    void __fastcall MenuWidescreen::ShapeDepthHook(
        void * self,
        void *,
        std::uint32_t depth
    )
    {
        MenuWidescreen & owner = GetInstance();
        MarkShapeSubmit( FlushShapeNode( &depth, 0x004DA741, 0x14 ) );
        owner.m_ShapeDepthHook->thiscall< void >( self, depth );
    }

    void __fastcall MenuWidescreen::ShapeStateHook(
        void * self,
        void *,
        std::uint32_t state
    )
    {
        MenuWidescreen & owner = GetInstance();
        auto * node = FlushShapeNode( &state, 0x004DA754, 0x14 );

        if (node != nullptr && *reinterpret_cast<std::uint32_t *>( node + 0x30 ) != state)
            node = nullptr;

        MarkShapeSubmit( node );
        owner.m_ShapeStateHook->thiscall< void >( self, state );
    }

    void __fastcall MenuWidescreen::ShapeDrawHook(
        void * self,
        void *,
        std::uint32_t x,
        std::uint32_t y,
        std::uint32_t extra
    )
    {
        MenuWidescreen & owner = GetInstance();
        auto * node = FlushShapeNode( &x, 0x004DA76F, 0x1C );

        if (node != nullptr && *reinterpret_cast<std::uint32_t *>( node + 0x20 ) != x)
            node = nullptr;

        MarkShapeSubmit( node );
        owner.m_ShapeDrawHook->thiscall< void >( self, x, y, extra );
        s_BackgroundSubmit = false;
    }

    void __fastcall MenuWidescreen::ShapeBatchHook(
        void * self,
        void *,
        void * batch,
        int mode,
        int count
    )
    {
        MenuWidescreen & owner = GetInstance();
        const auto caller = NFS5_RETURN_ADDRESS();
        const bool tagged = caller == 0x004DA712
            && s_BackgroundBatchIndex < s_BackgroundBatches.size()
            && s_BackgroundBatches[s_BackgroundBatchIndex] != 0;

        if (caller == 0x004DA712 && s_BackgroundBatchIndex < s_BackgroundBatches.size())
            ++s_BackgroundBatchIndex;

        if (tagged)
            s_BackgroundSubmit = true;

        owner.m_ShapeBatchHook->thiscall< void >( self, batch, mode, count );

        if (tagged)
            s_BackgroundSubmit = false;
    }

    void MenuWidescreen::EnsureBackgroundDrawHook()
    {
        if (!m_Installed || !m_Settings.m_WidescreenMenus)
            return;

        void * background = BackgroundWindow();

        if (background == nullptr)
            return;

        void * * vtable = *reinterpret_cast<void * * *>( background );

        if (vtable == nullptr || !InGameImage( vtable ))
            return;

        void * draw = vtable[game::menu::WINDOW_DRAW_SLOT / sizeof( void * )];

        if (draw == nullptr || !InGameImage( draw ))
            return;

        const auto window_draw = reinterpret_cast<void *>( game::menu::WINDOW_DRAW.m_Address.Get() );

        // The shared Window::draw hook already marks this window when that method is the paint slot.
        if (draw == window_draw && m_WindowHook)
            return;

        if (draw == m_BackgroundDrawTarget && m_BackgroundDrawHook)
            return;

        m_BackgroundDrawHook.reset();
        m_BackgroundDrawTarget = nullptr;

        auto created = safetyhook::InlineHook::create( draw, reinterpret_cast<void *>( &BackgroundWindowDrawHook ) );

        if (!created)
        {
            LOG_ERROR( "Menu background draw at {:08X} failed to hook, background tiles may keep the UI stretch",
                reinterpret_cast<std::uintptr_t>( draw ) );
            return;
        }

        m_BackgroundDrawHook = std::make_unique<safetyhook::InlineHook>( std::move( *created ) );
        m_BackgroundDrawTarget = draw;
        LOG_INFO( "Menu background draw hooked at {:08X}", reinterpret_cast<std::uintptr_t>( draw ) );
    }

    void MenuWidescreen::BackgroundPaintHook(
        safetyhook::Context &
    )
    {
        s_BackgroundPaint = true;
    }

    void MenuWidescreen::BackgroundPaintEndHook(
        safetyhook::Context &
    )
    {
        s_BackgroundPaint = false;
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

        m_ShapeHook = hook::CreateInline( "IntroShapeBlit", game::hud::SHAPE_BLIT.m_Address, game::hud::SHAPE_BLIT.m_Signature,
            reinterpret_cast<void *>( &ShapeBlitHook ) );

        if (!m_ShapeHook)
            LOG_ERROR( "Shape blit does not match, intro images stay 640x480" );

        m_BootTileHook = hook::CreateInline( "BootTileBlit", game::menu::BOOT_TILE_BLIT.m_Address, game::menu::BOOT_TILE_BLIT.m_Signature,
            reinterpret_cast<void *>( &BootTileHook ) );

        if (!m_BootTileHook)
            LOG_ERROR( "Boot tile blit does not match, the loadscrn picture stays in the top-left corner" );

        const auto window_draw = game::menu::WINDOW_DRAW.m_Address.Get();
        std::string_view window_signature = game::menu::WINDOW_DRAW.m_Signature;

        if (!hook::MatchBytes( window_draw, window_signature ))
        {
            window_signature = hook::MatchBytes( window_draw, game::menu::WINDOW_DRAW_LEA )
                ? game::menu::WINDOW_DRAW_LEA
                : game::menu::WINDOW_DRAW_MOV;
        }

        m_WindowHook = hook::CreateInline( "MenuWindowDraw", window_draw, window_signature,
            reinterpret_cast<void *>( &WindowDrawHook ) );

        if (!m_WindowHook)
            LOG_ERROR( "Menu window draw does not match, background tiles may keep the UI stretch" );

        m_FrontEndPaintHook = hook::CreateInline( "MenuFrontEndPaint", game::menu::FRONT_END_PAINT.m_Address,
            game::menu::FRONT_END_PAINT.m_Signature, reinterpret_cast<void *>( &FrontEndPaintHook ) );

        if (!m_FrontEndPaintHook)
            LOG_ERROR( "Menu front-end paint does not match, the background draw hook is installed from the next menu draw" );

        m_BackgroundPaintHook = hook::CreateMid( "MenuBackgroundPaint", game::menu::BACKGROUND_PAINT.m_Address,
            game::menu::BACKGROUND_PAINT.m_Signature, &BackgroundPaintHook );
        m_BackgroundPaintEndHook = hook::CreateMid( "MenuBackgroundPaintEnd", game::menu::BACKGROUND_PAINT_END.m_Address,
            game::menu::BACKGROUND_PAINT_END.m_Signature, &BackgroundPaintEndHook );

        if (!m_BackgroundPaintHook || !m_BackgroundPaintEndHook)
            LOG_ERROR( "Menu background paint does not match, background tiles may keep the UI stretch" );

        m_ShapeNodeHook = hook::CreateInline( "MenuShapeNode", game::menu::SHAPE_NODE_ALLOC.m_Address,
            game::menu::SHAPE_NODE_ALLOC.m_Signature, reinterpret_cast<void *>( &ShapeNodeHook ) );
        m_ShapeFlushHook = hook::CreateInline( "MenuShapeFlush", game::menu::SHAPE_FLUSH.m_Address,
            game::menu::SHAPE_FLUSH.m_Signature, reinterpret_cast<void *>( &ShapeFlushHook ) );
        m_ShapeDepthHook = hook::CreateInline( "MenuShapeDepth", game::menu::SHAPE_SUBMIT_DEPTH.m_Address,
            game::menu::SHAPE_SUBMIT_DEPTH.m_Signature, reinterpret_cast<void *>( &ShapeDepthHook ) );
        m_ShapeStateHook = hook::CreateInline( "MenuShapeState", game::menu::SHAPE_SUBMIT_STATE.m_Address,
            game::menu::SHAPE_SUBMIT_STATE.m_Signature, reinterpret_cast<void *>( &ShapeStateHook ) );
        m_ShapeDrawHook = hook::CreateInline( "MenuShapeDraw", game::menu::SHAPE_SUBMIT_DRAW.m_Address,
            game::menu::SHAPE_SUBMIT_DRAW.m_Signature, reinterpret_cast<void *>( &ShapeDrawHook ) );
        m_ShapeBatchHook = hook::CreateInline( "MenuShapeBatch", game::menu::SHAPE_BATCH_DRAW.m_Address,
            game::menu::SHAPE_BATCH_DRAW.m_Signature, reinterpret_cast<void *>( &ShapeBatchHook ) );

        if (!m_ShapeNodeHook || !m_ShapeFlushHook || !m_ShapeDepthHook || !m_ShapeStateHook || !m_ShapeDrawHook || !m_ShapeBatchHook)
            LOG_ERROR( "Menu shape submit does not match, background tiles may keep the UI stretch" );

        game::ThrashDriver::GetInstance().AddLoadListener( [this] ( HMODULE module )
        {
            OnDriverLoaded( module );
        } );

        if (HMODULE loaded = game::ThrashDriver::GetInstance().GetModule())
            OnDriverLoaded( loaded );

        m_Installed = true;
        LOG_INFO( "Widescreen menus installed, UI max aspect {:.4f}, UI stretch {}, menu FOV multiplier {:.3f}",
            settings.m_MenuUiMaxAspect, settings.m_MenuUiStretchScreen ? "screen" : "16:9", settings.m_MenuFovMultiplier );
        return true;
    }

    void MenuWidescreen::Uninstall()
    {
        RestoreDrawHooks();
        m_BackgroundDrawHook.reset();
        m_BackgroundDrawTarget = nullptr;
        m_FrontEndPaintHook.reset();
        m_BackgroundPaintEndHook.reset();
        m_BackgroundPaintHook.reset();
        m_ShapeBatchHook.reset();
        m_ShapeDrawHook.reset();
        m_ShapeStateHook.reset();
        m_ShapeDepthHook.reset();
        m_ShapeFlushHook.reset();
        m_ShapeNodeHook.reset();
        m_WindowHook.reset();
        m_BootTileHook.reset();
        m_ShapeHook.reset();
        m_MouseHook.reset();
        s_BackgroundPaint = false;
        s_BackgroundDrawDepth = 0;
        s_BackgroundSubmit = false;
        s_FlushDepth = 0;
        s_BackgroundSerials.clear();
        s_BackgroundBatches.clear();
        s_BackgroundBatchIndex = 0;
        m_Installed = false;
    }
}
