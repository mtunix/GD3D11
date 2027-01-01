#pragma once
/*  Shared by MeshRaySSE and BspRaySSE: which of four planes can a ray hit from the front?

    The engine's one-sided tests, zCPolygon::CheckRayPolyIntersection and the triangle test of zCProgMeshProto, start
    alike: nd = normal * ray, num = distance - normal * origin, both rounded to 32 bits, and refused unless both sign
    bits are set and !( num < nd ). MayHit refuses a plane if nd, num or nd - num is above
        eps = 2^-18 * size + 1e-20,  size = sum over xyz of |normal| * ( |origin| + |ray| ), plus |distance|.
    Counting roundings (nd: 3 here, 4 there; num: 4 and 5; one for nd - num) at 2^-23 each, the worst of any x87
    precision and rounding mode, the two sides differ by at most 10 * 2^-23 * size; eps is 32 of those units. 1e-20
    covers underflow. No limit on coordinates or normal lengths is needed: a product that overflows makes size infinite,
    and compares with an infinite or NaN eps or a NaN value are false, so the plane is kept. (With SSE flush-to-zero or
    directed rounding, which nothing here sets, that holds for values up to 1e17.)  */
#include "../Fixes.h"

#include <emmintrin.h>

namespace Gdx::Fixes::RayTest {
    struct Float3 { float x, y, z; };
    struct Plane { float distance; Float3 normal; };

    /** A ray spread over four lanes, tested against four planes at a time. */
    class RayPlaneTest {
    public:
        RayPlaneTest( const Float3& o, const Float3& d )
            : ox( _mm_set1_ps( o.x ) ), oy( _mm_set1_ps( o.y ) ), oz( _mm_set1_ps( o.z ) ),
              dx( _mm_set1_ps( d.x ) ), dy( _mm_set1_ps( d.y ) ), dz( _mm_set1_ps( d.z ) ),
              sx( _mm_add_ps( Abs( ox ), Abs( dx ) ) ), sy( _mm_add_ps( Abs( oy ), Abs( dy ) ) ), sz( _mm_add_ps( Abs( oz ), Abs( dz ) ) ) {}

        /** Bit i is set unless the engine's test is sure to refuse the i-th plane. */
        unsigned MayHit( const Plane* p0, const Plane* p1, const Plane* p2, const Plane* p3 ) const {
            __m128 w = _mm_loadu_ps( &p0->distance );
            __m128 x = _mm_loadu_ps( &p1->distance );
            __m128 y = _mm_loadu_ps( &p2->distance );
            __m128 z = _mm_loadu_ps( &p3->distance );
            _MM_TRANSPOSE4_PS( w, x, y, z );   // now distances and normals
            const __m128 nd = Dot( x, y, z, dx, dy, dz );
            const __m128 num = _mm_sub_ps( w, Dot( x, y, z, ox, oy, oz ) );
            const __m128 size = _mm_add_ps( Dot( Abs( x ), Abs( y ), Abs( z ), sx, sy, sz ), Abs( w ) );
            const __m128 eps = _mm_add_ps( _mm_mul_ps( size, _mm_set1_ps( 0x1p-18f ) ), _mm_set1_ps( 1e-20f ) );
            // eps < value, false for NaN: such a plane is kept
            const __m128 miss = _mm_or_ps( _mm_or_ps( _mm_cmplt_ps( eps, nd ), _mm_cmplt_ps( eps, num ) ),
                _mm_cmplt_ps( eps, _mm_sub_ps( nd, num ) ) );
            return ~static_cast<unsigned>( _mm_movemask_ps( miss ) ) & 0xF;
        }

    private:
        static __m128 Abs( const __m128& v ) { return _mm_andnot_ps( _mm_set1_ps( -0.0f ), v ); }
        static __m128 Dot( const __m128& ax, const __m128& ay, const __m128& az, const __m128& bx, const __m128& by, const __m128& bz ) {
            return _mm_add_ps( _mm_add_ps( _mm_mul_ps( ax, bx ), _mm_mul_ps( ay, by ) ), _mm_mul_ps( az, bz ) );
        }
        __m128 ox, oy, oz, dx, dy, dz;
        __m128 sx, sy, sz;   // |origin| + |ray| per axis
    };
}
