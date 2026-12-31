#ifndef RIVER_FLOW_LAB
#include "pch.h"
#endif
#include "RiverFlow.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <numeric>
#include <queue>

namespace RiverFlow {
namespace {
    constexpr float kCellSize = 64.0f;
    constexpr size_t kMaxGridCells = 16'000'000;     // the directory of a bigger world gets coarser cells
    constexpr int   kBlock = 32;                     // cells a side of a sparse raster block
    constexpr float kMaxExtent = 1e8f;               // world units (1000 km); anything wider is a broken vertex

    // Limits of the solve, far above what any known world needs
    constexpr int    kMaxFlowCells = 1'000'000;
    constexpr size_t kMaxFactor = 8'000'000;         // numbers in the coarse solve's factor
    constexpr double kMaxFactorWork = 4e9;
    constexpr int    kMaxBlockShift = 8;
    constexpr double kTolerance = 1e-4, kGoodEnough = 0.05;   // relative error aimed at; above the second there is no current

    // Reading the geometry
    constexpr float kFlatNormalY = 0.77f;            // steeper water is a fall (WaterFlatness in WaterShading.hlsl)
    constexpr float kFloorBelowSurface = 5.0f;       // the same three rules as ShoreField.cpp
    constexpr float kOverhangClearance = 250.0f;
    constexpr float kNoFloorDepth = 1000.0f;
    constexpr float kMaxStep = 80.0f;                // height step between neighbour cells that only a fall may bridge
    constexpr int   kFallReach = 2;                  // cells around a fall where it may
    constexpr float kNone = -FLT_MAX;

    // Finding springs and drains
    constexpr float kSpringRise = 150.0f;            // smaller humps and hollows of a river's surface are mesh noise
    constexpr float kDrainDepth = 250.0f;
    constexpr float kMinDrop = 60.0f;                // water that falls less than this from end to end stands still
    constexpr int   kDryDistance = 20;               // cells from any running water ...
    constexpr size_t kDryCells = 200;                // ... over this many cells: a stretch without a spring
    constexpr int   kHumpReach = 300;                // cells from the top of such a stretch to the water that feeds it
    constexpr int   kHumpPool = 12;
    constexpr float kPlateau = 5.0f;                 // a spring or drain reaches over water this level
    constexpr float kOpenWater = 25.0f;              // cells from the banks: water this wide ...
    constexpr size_t kSeaCells = 100'000;            // ... over this many cells is the sea
    constexpr float kSeaSwell = 100.0f;              // height range of the sea's surface within a block
    constexpr float kSeaReach = 60.0f;               // cells of the sea kept around a river's mouth

    // The flow
    constexpr float kDrainLength = 36.0f;            // cells a current runs on into a lake or the sea before it is gone
    constexpr int   kReachBlock = 16;                // cells a side of the blocks that even out a river's strength ...
    constexpr int   kReachPasses = 6;                // ... over this many blocks up and down the river
    constexpr float kFaintFlow = 0.02f;              // share of the usual strength below which water rather stands
    constexpr float kUnitDischarge = 0.8f;           // m^2/s, the usual flow through a metre of width
    constexpr float kManning = 0.035f;               // roughness of a natural stream bed
    constexpr float kGravity = 9.81f;
    constexpr float kMaxSpeed = 6.0f;                // m/s
    constexpr float kFoamLife = 4.0f;                // seconds white water takes to fade
    constexpr float kMinSpeedOut = 3.0f;             // world units per second; slower water counts as calm

    float Smooth( float a, float b, float x ) {
        const float t = std::clamp( ( x - a ) / ( b - a ), 0.0f, 1.0f );
        return t * t * ( 3.0f - 2.0f * t );
    }

    uint16_t ToHalf( float f ) {
        const uint32_t u = std::bit_cast<uint32_t>( f );
        const uint32_t sign = ( u >> 16 ) & 0x8000u;
        const int exponent = static_cast<int>( ( u >> 23 ) & 0xFF ) - 112;
        const uint32_t mantissa = u & 0x7FFFFFu;
        if ( exponent <= 0 ) return static_cast<uint16_t>( sign );
        if ( exponent >= 31 ) return static_cast<uint16_t>( sign | 0x7BFFu );
        const uint32_t rounded = ( ( static_cast<uint32_t>( exponent ) << 10 ) | ( mantissa >> 13 ) ) + ( ( mantissa >> 12 ) & 1u );
        return static_cast<uint16_t>( sign | std::min( rounded, 0x7BFFu ) );
    }

    struct Block {
        using Layer = std::array<float, kBlock * kBlock>;
        struct Motion { Layer X = {}, Z = {}; };
        Layer Water;
        std::unique_ptr<Layer> Fall, Top, Floor;     // where there are any
        std::unique_ptr<Motion> Scroll;
        Block() { Water.fill( kNone ); }

        static float Get( const std::unique_ptr<Layer>& layer, int i ) { return layer ? ( *layer )[i] : kNone; }
        static void Raise( std::unique_ptr<Layer>& layer, int i, float y ) {
            if ( !layer ) { layer = std::make_unique<Layer>(); layer->fill( kNone ); }
            ( *layer )[i] = std::max( ( *layer )[i], y );
        }
    };
    enum EWater : uint8_t { WATER_ANY, WATER_SEA, WATER_FAR_SEA };

    struct UnionFind {
        std::vector<int> Parent;
        explicit UnionFind( size_t n ) : Parent( n ) { std::iota( Parent.begin(), Parent.end(), 0 ); }
        int Find( int i ) {
            while ( Parent[i] != i ) { Parent[i] = Parent[Parent[i]]; i = Parent[i]; }
            return i;
        }
    };

    /** Symmetric positive definite five-point system on the cell graph: conjugate gradients, preconditioned by one Gauss-Seidel
        sweep each way around an exact solve on the pieces of 8x8 blocks. A river is a long thin domain, which that coarse solve carries. */
    class NetworkSolver {
    public:
        // Edge 0 of cell i goes to its +x neighbour, edge 1 to +z; -1 = none
        const std::vector<std::array<int, 4>>& Next;    // +x, +z, -x, -z
        const std::vector<std::array<float, 2>>& K;
        std::vector<float> Diagonal;                    // leak included

        NetworkSolver( const std::vector<std::array<int, 4>>& next, const std::vector<std::array<float, 2>>& k, const std::vector<float>& leak,
                       const std::vector<int>& cellX, const std::vector<int>& cellZ ) : Next( next ), K( k ) {
            const size_t n = next.size();
            Diagonal = leak;
            for ( size_t i = 0; i < n; ++i ) for ( int e = 0; e < 4; ++e ) Diagonal[i] += Conductance( static_cast<int>( i ), e );
            for ( int shift = 3; !BuildCoarse( leak, cellX, cellZ, shift ); ++shift ) {}
        }

        float Conductance( int i, int e ) const {
            const int j = Next[i][e];
            return j < 0 ? 0.0f : ( e < 2 ? K[i][e] : K[j][e - 2] );
        }

        /** The relative error left over, measured afresh. */
        double Solve( const std::vector<float>& b, std::vector<double>& x, double tolerance, int maxIterations ) {
            const size_t n = b.size();
            std::vector<double> r( n ), z( n ), p( n ), q( n );
            double bb = 0.0;
            for ( float v : b ) bb += static_cast<double>( v ) * v;
            if ( bb <= 0.0 ) return 0.0;
            auto remaining = [&]() {
                Multiply( x, q );
                for ( size_t i = 0; i < n; ++i ) r[i] = b[i] - q[i];
                return std::sqrt( Dot( r, r ) / bb );
            };
            remaining();
            Precondition( r, z );
            p = z;
            double rz = Dot( r, z );
            for ( Iterations = 0; Iterations < maxIterations && rz > 0.0; ++Iterations ) {
                if ( Dot( r, r ) <= tolerance * tolerance * bb ) break;
                Multiply( p, q );
                const double pq = Dot( p, q );
                if ( pq <= 0.0 ) break;
                const double alpha = rz / pq;
                for ( size_t i = 0; i < n; ++i ) { x[i] += alpha * p[i]; r[i] -= alpha * q[i]; }
                Precondition( r, z );
                const double next = Dot( r, z );
                const double beta = next / rz;
                rz = next;
                for ( size_t i = 0; i < n; ++i ) p[i] = z[i] + beta * p[i];
            }
            return remaining();
        }
        int Iterations = 0;

    private:
        std::vector<int> Aggregate, Order, First;       // coarse index of a cell; skyline factor: first column per row
        std::vector<size_t> RowStart;
        std::vector<double> Factor;
        std::vector<double> CoarseB, Residual;
        size_t CoarseCount = 0;

        static double Dot( const std::vector<double>& a, const std::vector<double>& b ) {
            double s = 0.0;
            for ( size_t i = 0; i < a.size(); ++i ) s += a[i] * b[i];
            return s;
        }
        void Multiply( const std::vector<double>& x, std::vector<double>& y ) const {
            for ( size_t i = 0; i < x.size(); ++i ) {
                double s = Diagonal[i] * x[i];
                for ( int e = 0; e < 4; ++e ) if ( const int j = Next[i][e]; j >= 0 ) s -= ( e < 2 ? K[i][e] : K[j][e - 2] ) * x[j];
                y[i] = s;
            }
        }
        void Precondition( const std::vector<double>& r, std::vector<double>& z ) {
            const int n = static_cast<int>( r.size() );
            for ( int i = 0; i < n; ++i ) {   // forward sweep from zero: only earlier cells count
                double s = r[i];
                for ( int e = 0; e < 4; ++e ) if ( const int j = Next[i][e]; j >= 0 && j < i ) s += ( e < 2 ? K[i][e] : K[j][e - 2] ) * z[j];
                z[i] = s / Diagonal[i];
            }
            Multiply( z, Residual );
            std::fill( CoarseB.begin(), CoarseB.end(), 0.0 );
            for ( int i = 0; i < n; ++i ) CoarseB[Aggregate[i]] += r[i] - Residual[i];
            SolveCoarse();
            for ( int i = 0; i < n; ++i ) z[i] += CoarseB[Aggregate[i]];
            for ( int i = n - 1; i >= 0; --i ) {
                double s = r[i];
                for ( int e = 0; e < 4; ++e ) if ( const int j = Next[i][e]; j >= 0 ) s += ( e < 2 ? K[i][e] : K[j][e - 2] ) * z[j];
                z[i] = s / Diagonal[i];
            }
        }
        void SolveCoarse() {
            const int n = static_cast<int>( CoarseCount );
            for ( int i = 0; i < n; ++i ) {
                const double* row = &Factor[RowStart[i]] - First[i];
                double s = CoarseB[i];
                for ( int j = First[i]; j < i; ++j ) s -= row[j] * CoarseB[j];
                CoarseB[i] = s / row[i];
            }
            for ( int i = n - 1; i >= 0; --i ) {
                const double* row = &Factor[RowStart[i]] - First[i];
                const double v = CoarseB[i] /= row[i];
                for ( int j = First[i]; j < i; ++j ) CoarseB[j] -= row[j] * v;
            }
        }
        /** False if blocks of 1 << shift cells make the factor too much work. */
        bool BuildCoarse( const std::vector<float>& leak, const std::vector<int>& cellX, const std::vector<int>& cellZ, int shift ) {
            const int n = static_cast<int>( Next.size() );
            // Aggregates: the pieces of each block that hang together by strong edges
            UnionFind uf( n );
            for ( int i = 0; i < n; ++i ) {
                for ( int e = 0; e < 2; ++e ) {
                    const int j = Next[i][e];
                    if ( j < 0 || ( cellX[i] >> shift ) != ( cellX[j] >> shift ) || ( cellZ[i] >> shift ) != ( cellZ[j] >> shift ) ) continue;
                    if ( K[i][e] * 50.0f < std::min( Diagonal[i], Diagonal[j] ) ) continue;
                    uf.Parent[uf.Find( i )] = uf.Find( j );
                }
            }
            std::vector<int> id( n, -1 );
            Aggregate.resize( n );
            int count = 0;
            for ( int i = 0; i < n; ++i ) { int& c = id[uf.Find( i )]; if ( c < 0 ) c = count++; Aggregate[i] = c; }
            Release( id );

            std::vector<std::vector<int>> links( count );
            for ( int i = 0; i < n; ++i ) for ( int e = 0; e < 2; ++e ) if ( const int j = Next[i][e]; j >= 0 && Aggregate[i] != Aggregate[j] ) {
                links[Aggregate[i]].push_back( Aggregate[j] );
                links[Aggregate[j]].push_back( Aggregate[i] );
            }
            for ( auto& l : links ) { std::sort( l.begin(), l.end() ); l.erase( std::unique( l.begin(), l.end() ), l.end() ); }
            // Breadth-first from the far end of each piece keeps the factor's band as narrow as the river
            std::vector<int> position( count, -1 ), queue;
            std::vector<uint8_t> seen( count, 0 );
            queue.reserve( count );
            for ( int s = 0; s < count; ++s ) {
                if ( seen[s] ) continue;
                std::vector<int> piece{ s };
                seen[s] = 1;
                for ( size_t h = 0; h < piece.size(); ++h ) for ( int j : links[piece[h]] ) if ( !seen[j] ) { seen[j] = 1; piece.push_back( j ); }
                const size_t begin = queue.size();
                queue.push_back( piece.back() );
                position[piece.back()] = static_cast<int>( begin );
                for ( size_t h = begin; h < queue.size(); ++h ) for ( int j : links[queue[h]] ) if ( position[j] < 0 ) {
                    position[j] = static_cast<int>( queue.size() );
                    queue.push_back( j );
                }
            }
            for ( int& a : Aggregate ) a = position[a];

            CoarseCount = count;
            First.resize( count );
            for ( int c = 0; c < count; ++c ) {
                int first = position[c];
                for ( int j : links[c] ) first = std::min( first, position[j] );
                First[position[c]] = first;
            }
            Release( links );
            RowStart.resize( static_cast<size_t>( count ) + 1 );
            RowStart[0] = 0;
            double work = 0.0;
            for ( int c = 0; c < count; ++c ) {
                const size_t row = static_cast<size_t>( c - First[c] ) + 1;
                RowStart[c + 1] = RowStart[c] + row;
                work += static_cast<double>( row ) * row;
            }
            if ( ( RowStart[count] > kMaxFactor || work > kMaxFactorWork ) && shift < kMaxBlockShift ) return false;
            Factor.assign( RowStart[count], 0.0 );
            auto at = [&]( int row, int col ) -> double& { return Factor[RowStart[row] + ( col - First[row] )]; };
            for ( int i = 0; i < n; ++i ) {
                at( Aggregate[i], Aggregate[i] ) += leak[i];
                for ( int e = 0; e < 2; ++e ) if ( const int j = Next[i][e]; j >= 0 && Aggregate[i] != Aggregate[j] ) {
                    const int a = Aggregate[i], b = Aggregate[j];
                    at( a, a ) += K[i][e];
                    at( b, b ) += K[i][e];
                    at( std::max( a, b ), std::min( a, b ) ) -= K[i][e];
                }
            }
            for ( int i = 0; i < count; ++i ) {   // Cholesky within the skyline
                double* ri = &Factor[RowStart[i]] - First[i];
                for ( int j = First[i]; j <= i; ++j ) {
                    const double* rj = &Factor[RowStart[j]] - First[j];
                    double s = ri[j];
                    for ( int k = std::max( First[i], First[j] ); k < j; ++k ) s -= ri[k] * rj[k];
                    if ( j < i ) ri[j] = s / rj[j];
                    else ri[i] = std::sqrt( std::max( s, 1e-9 ) );
                }
            }
            CoarseB.resize( count );
            Residual.resize( n );
            return true;
        }
        template <typename T> static void Release( std::vector<T>& v ) { std::vector<T>().swap( v ); }
    };
}

struct Baker::Impl {
    float MinX = 0.0f, MinZ = 0.0f, Cell = kCellSize;
    int BlocksX = 0, BlocksZ = 0;
    const char* Problem = nullptr;
    std::vector<std::unique_ptr<Block>> Blocks;
    std::vector<uint8_t> BlockWater;          // EWater per block

    // The cells that matter, compact
    std::vector<int> X, Z;
    std::vector<std::array<int, 4>> Next;   // +x, +z, -x, -z
    std::vector<float> Height, Depth, Bank;   // surface; water under it; cells to the nearest bank
    std::vector<float> ScrollX, ScrollZ;      // the texture's own motion
    std::vector<uint8_t> IsFall, IsSea;

    int Width() const { return BlocksX * kBlock; }
    int Depths() const { return BlocksZ * kBlock; }
    Block* At( int x, int z ) const { return x < 0 || z < 0 || x >= Width() || z >= Depths() ? nullptr : Blocks[static_cast<size_t>( z / kBlock ) * BlocksX + x / kBlock].get(); }
    static int In( int x, int z ) { return ( z % kBlock ) * kBlock + x % kBlock; }

    /** Every cell centre inside the triangle's xz projection, with its height there. */
    template <typename Write>
    void Rasterize( const Vec3& a, const Vec3& b, const Vec3& c, Write&& write ) const {
        const float ax = ( a.x - MinX ) / Cell - 0.5f, az = ( a.z - MinZ ) / Cell - 0.5f;
        const float bx = ( b.x - MinX ) / Cell - 0.5f, bz = ( b.z - MinZ ) / Cell - 0.5f;
        const float cx = ( c.x - MinX ) / Cell - 0.5f, cz = ( c.z - MinZ ) / Cell - 0.5f;
        const float area = ( bx - ax ) * ( cz - az ) - ( bz - az ) * ( cx - ax );
        if ( !std::isfinite( area ) || std::abs( area ) < 1e-6f ) return;
        auto inside = []( float v, int size ) { return static_cast<int>( std::clamp( v, -1.0f, static_cast<float>( size ) ) ); };
        const int x0 = std::max( 0, inside( std::ceil( std::min( { ax, bx, cx } ) ), Width() ) );
        const int x1 = std::min( Width() - 1, inside( std::floor( std::max( { ax, bx, cx } ) ), Width() ) );
        const int z0 = std::max( 0, inside( std::ceil( std::min( { az, bz, cz } ) ), Depths() ) );
        const int z1 = std::min( Depths() - 1, inside( std::floor( std::max( { az, bz, cz } ) ), Depths() ) );
        const float inv = 1.0f / area;
        for ( int z = z0; z <= z1; ++z ) {
            const float row0 = ( cx - bx ) * ( z - bz ), row1 = ( ax - cx ) * ( z - cz );
            for ( int x = x0; x <= x1; ++x ) {
                const float w0 = ( row0 - ( cz - bz ) * ( x - bx ) ) * inv;
                const float w1 = ( row1 - ( az - cz ) * ( x - cx ) ) * inv;
                const float w2 = 1.0f - w0 - w1;
                if ( w0 >= -1e-4f && w1 >= -1e-4f && w2 >= -1e-4f ) write( x, z, w0 * a.y + w1 * b.y + w2 * c.y );
            }
        }
    }

    /** Points on the triangle no further apart than half a cell: marks falls, which may stand upright. */
    template <typename Write>
    void Scatter( const Vec3& a, const Vec3& b, const Vec3& c, Write&& write ) const {
        auto length = []( const Vec3& p, const Vec3& q ) { return std::hypot( p.x - q.x, p.z - q.z ); };
        const float longest = std::max( { length( a, b ), length( b, c ), length( c, a ) } );
        if ( !( longest < kMaxExtent ) ) return;
        const int n = std::clamp( static_cast<int>( longest / ( Cell * 0.5f ) ) + 1, 1, 512 );
        for ( int i = 0; i <= n; ++i ) for ( int j = 0; i + j <= n; ++j ) {
            const float u = static_cast<float>( i ) / n, v = static_cast<float>( j ) / n, w = 1.0f - u - v;
            const int x = static_cast<int>( std::floor( ( w * a.x + u * b.x + v * c.x - MinX ) / Cell ) );
            const int z = static_cast<int>( std::floor( ( w * a.z + u * b.z + v * c.z - MinZ ) / Cell ) );
            if ( x >= 0 && z >= 0 && x < Width() && z < Depths() ) write( x, z, w * a.y + u * b.y + v * c.y );
        }
    }

    Block& Touch( int x, int z ) {
        auto& b = Blocks[static_cast<size_t>( z / kBlock ) * BlocksX + x / kBlock];
        if ( !b ) b = std::make_unique<Block>();
        return *b;
    }

    static float Surface( const Block& b, int i ) {
        const float fall = Block::Get( b.Fall, i ), top = Block::Get( b.Top, i ), floor = Block::Get( b.Floor, i );
        const float y = b.Water[i] != kNone ? b.Water[i] : fall;
        if ( y == kNone ) return kNone;
        const bool land = top != kNone && ( floor == kNone || top - floor < kOverhangClearance );
        return land && fall == kNone ? kNone : y;
    }

    void DropFarSea();
    void BuildCells();
    void FindExtrema( bool maxima, std::vector<std::vector<int>>& out ) const;
    std::unique_ptr<Field> Pack( const std::vector<float>& vx, const std::vector<float>& vz, const std::vector<float>& white ) const;
    std::unique_ptr<Field> Solve();
};

Baker::Baker( float minX, float minZ, float maxX, float maxZ ) : m( std::make_unique<Impl>() ) {
    m->MinX = minX;
    m->MinZ = minZ;
    if ( !( maxX - minX < kMaxExtent && maxZ - minZ < kMaxExtent ) ) {   // NaN too
        m->Problem = "a water vertex is broken";
        return;   // no blocks: everything added falls outside
    }
    const float w = std::max( maxX - minX, kCellSize ), d = std::max( maxZ - minZ, kCellSize );
    m->Cell = std::max( kCellSize, std::sqrt( w * d / static_cast<float>( kMaxGridCells ) ) );
    for ( ;; m->Cell *= 1.25f ) {   // a long thin world rounds up to many more blocks
        m->BlocksX = static_cast<int>( std::ceil( w / ( m->Cell * kBlock ) ) );
        m->BlocksZ = static_cast<int>( std::ceil( d / ( m->Cell * kBlock ) ) );
        if ( static_cast<size_t>( m->BlocksX ) * m->BlocksZ <= kMaxGridCells / ( kBlock * kBlock ) + 1024 ) break;
    }
    m->Blocks.resize( static_cast<size_t>( m->BlocksX ) * m->BlocksZ );
}
Baker::~Baker() = default;

void Baker::AddWater( const Vec3& a, const Vec3& b, const Vec3& c, float scrollX, float scrollZ ) {
    const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
    const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    const float length = std::sqrt( nx * nx + ny * ny + nz * nz );
    if ( length <= 0.0f ) return;
    if ( std::abs( ny ) < kFlatNormalY * length ) {
        m->Scatter( a, b, c, [&]( int x, int z, float y ) { Block::Raise( m->Touch( x, z ).Fall, Impl::In( x, z ), y ); } );
        return;
    }
    m->Rasterize( a, b, c, [&]( int x, int z, float y ) {
        Block& block = m->Touch( x, z );
        const int i = Impl::In( x, z );
        if ( y <= block.Water[i] ) return;
        block.Water[i] = y;
        if ( !block.Scroll && ( scrollX != 0.0f || scrollZ != 0.0f ) ) block.Scroll = std::make_unique<Block::Motion>();
        if ( block.Scroll ) { block.Scroll->X[i] = scrollX; block.Scroll->Z[i] = scrollZ; }
    } );
}

void Baker::AddGround( const Vec3& a, const Vec3& b, const Vec3& c ) {
    m->Rasterize( a, b, c, [&]( int x, int z, float y ) {
        Block* block = m->At( x, z );
        if ( !block ) return;
        const int i = Impl::In( x, z );
        const float water = block->Water[i] != kNone ? block->Water[i] : Block::Get( block->Fall, i );
        if ( water == kNone ) return;
        Block::Raise( y < water - kFloorBelowSurface ? block->Floor : block->Top, i, y );
    } );
}

std::unique_ptr<Field> Baker::Solve() { return m->Solve(); }
const char* Baker::Problem() const { return m->Problem; }

/** Finds the open sea by whole blocks and frees all of it that is away from any shore, before it costs memory per cell. */
void Baker::Impl::DropFarSea() {
    BlockWater.assign( Blocks.size(), WATER_ANY );
    auto isOpen = [&]( size_t b ) {
        if ( !Blocks[b] ) return false;
        float lo = FLT_MAX, hi = -FLT_MAX;
        for ( int i = 0; i < kBlock * kBlock; ++i ) {
            const float y = Surface( *Blocks[b], i );
            if ( y == kNone ) return false;
            lo = std::min( lo, y );
            hi = std::max( hi, y );
        }
        return hi - lo < kSeaSwell;
    };
    std::vector<uint8_t> open( Blocks.size() );
    for ( size_t b = 0; b < Blocks.size(); ++b ) open[b] = isOpen( b );
    std::vector<int> group;
    for ( size_t s = 0; s < Blocks.size(); ++s ) {
        if ( !open[s] ) continue;
        group.assign( 1, static_cast<int>( s ) );
        open[s] = 0;
        for ( size_t h = 0; h < group.size(); ++h ) {
            const int x = group[h] % BlocksX, z = group[h] / BlocksX;
            auto visit = [&]( int nx, int nz ) {
                if ( nx < 0 || nz < 0 || nx >= BlocksX || nz >= BlocksZ || !open[static_cast<size_t>( nz ) * BlocksX + nx] ) return;
                open[static_cast<size_t>( nz ) * BlocksX + nx] = 0;
                group.push_back( nz * BlocksX + nx );
            };
            visit( x - 1, z ); visit( x + 1, z ); visit( x, z - 1 ); visit( x, z + 1 );
        }
        if ( group.size() * kBlock * kBlock >= kSeaCells ) for ( int b : group ) BlockWater[b] = WATER_SEA;
    }
    const int reach = static_cast<int>( std::ceil( kSeaReach / kBlock ) );
    for ( int z = 0; z < BlocksZ; ++z ) for ( int x = 0; x < BlocksX; ++x ) {
        bool inner = true;
        for ( int nz = std::max( z - reach, 0 ); inner && nz <= std::min( z + reach, BlocksZ - 1 ); ++nz )
            for ( int nx = std::max( x - reach, 0 ); inner && nx <= std::min( x + reach, BlocksX - 1 ); ++nx )
                inner = BlockWater[static_cast<size_t>( nz ) * BlocksX + nx] != WATER_ANY;
        const size_t b = static_cast<size_t>( z ) * BlocksX + x;
        if ( inner ) { BlockWater[b] = WATER_FAR_SEA; Blocks[b].reset(); }
    }
}

void Baker::Impl::BuildCells() {
    DropFarSea();
    // All visible water, then its links
    std::vector<int> place( Blocks.size(), -1 );   // of a block among those there are
    int blocks = 0;
    for ( size_t b = 0; b < Blocks.size(); ++b ) if ( Blocks[b] ) place[b] = blocks++;
    std::vector<int> index( static_cast<size_t>( blocks ) * kBlock * kBlock, -1 );
    auto cellAt = [&]( int x, int z ) -> int* {
        const int b = place[static_cast<size_t>( z / kBlock ) * BlocksX + x / kBlock];
        return b < 0 ? nullptr : &index[static_cast<size_t>( b ) * kBlock * kBlock + In( x, z )];
    };
    auto collect = [&]( const std::vector<uint8_t>* keep ) {
        X.clear(); Z.clear(); Height.clear(); Depth.clear(); ScrollX.clear(); ScrollZ.clear(); IsFall.clear();
        for ( int bz = 0; bz < BlocksZ; ++bz ) for ( int bx = 0; bx < BlocksX; ++bx ) {
            const Block* b = Blocks[static_cast<size_t>( bz ) * BlocksX + bx].get();
            if ( !b ) continue;
            for ( int i = 0; i < kBlock * kBlock; ++i ) {
                const float y = Surface( *b, i );
                if ( y == kNone ) continue;
                const float floor = Block::Get( b->Floor, i );
                const int x = bx * kBlock + i % kBlock, z = bz * kBlock + i / kBlock;
                int& cell = *cellAt( x, z );
                if ( keep && !( *keep )[cell] ) { cell = -1; continue; }
                cell = static_cast<int>( X.size() );
                X.push_back( x );
                Z.push_back( z );
                Height.push_back( y );
                Depth.push_back( floor != kNone ? std::min( y - floor, kNoFloorDepth ) : kNoFloorDepth );
                ScrollX.push_back( b->Scroll ? b->Scroll->X[i] : 0.0f );
                ScrollZ.push_back( b->Scroll ? b->Scroll->Z[i] : 0.0f );
                IsFall.push_back( Block::Get( b->Fall, i ) != kNone );
            }
        }
        auto nearFall = [&]( int x, int z ) {
            for ( int dz = -kFallReach; dz <= kFallReach; ++dz ) for ( int dx = -kFallReach; dx <= kFallReach; ++dx )
                if ( const Block* b = At( x + dx, z + dz ); b && Block::Get( b->Fall, In( x + dx, z + dz ) ) != kNone ) return true;
            return false;
        };
        Next.assign( X.size(), { -1, -1, -1, -1 } );
        for ( size_t i = 0; i < X.size(); ++i ) for ( int e = 0; e < 2; ++e ) {
            const int x = X[i] + ( e == 0 ), z = Z[i] + ( e == 1 );
            if ( x >= Width() || z >= Depths() ) continue;
            const int* cell = cellAt( x, z );
            const int j = cell ? *cell : -1;
            if ( j < 0 || ( std::abs( Height[i] - Height[j] ) > kMaxStep && !nearFall( X[i], Z[i] ) ) ) continue;
            Next[i][e] = j;
            Next[j][e + 2] = static_cast<int>( i );
        }
    };
    collect( nullptr );

    // Cells to the nearest bank, breadth first
    auto measureBanks = [&]() {
        Bank.assign( X.size(), FLT_MAX );
        std::vector<int> queue;
        auto farSea = [&]( int x, int z ) { return x >= 0 && z >= 0 && x < Width() && z < Depths() && BlockWater[static_cast<size_t>( z / kBlock ) * BlocksX + x / kBlock] == WATER_FAR_SEA; };
        constexpr int dx[4] = { 1, 0, -1, 0 }, dz[4] = { 0, 1, 0, -1 };
        for ( size_t i = 0; i < X.size(); ++i ) for ( int e = 0; e < 4; ++e )
            if ( Next[i][e] < 0 && Bank[i] == FLT_MAX && !farSea( X[i] + dx[e], Z[i] + dz[e] ) ) { Bank[i] = 1.0f; queue.push_back( static_cast<int>( i ) ); }
        for ( size_t h = 0; h < queue.size(); ++h ) for ( int j : Next[queue[h]] ) if ( j >= 0 && Bank[j] == FLT_MAX ) { Bank[j] = Bank[queue[h]] + 1.0f; queue.push_back( j ); }
    };
    measureBanks();

    // The sea takes rivers up but has no current of its own: keep it around the mouths only
    const size_t all = X.size();
    std::vector<uint8_t> keep( all, 1 ), sea( all, 0 ), seen( all, 0 );
    std::vector<int> body;
    auto grow = [&]( size_t start, auto&& accept ) {
        body.assign( 1, static_cast<int>( start ) );
        seen[start] = 1;
        for ( size_t h = 0; h < body.size(); ++h ) for ( int j : Next[body[h]] ) if ( j >= 0 && !seen[j] && accept( j ) ) { seen[j] = 1; body.push_back( j ); }
    };
    auto spread = [&]( std::vector<float>& distance, float reach, auto&& accept ) {   // breadth first from the cells at 0
        std::vector<int> queue;
        for ( size_t i = 0; i < all; ++i ) if ( distance[i] == 0.0f ) queue.push_back( static_cast<int>( i ) );
        for ( size_t h = 0; h < queue.size(); ++h ) {
            const float next = distance[queue[h]] + 1.0f;
            if ( next > reach ) break;
            for ( int j : Next[queue[h]] ) if ( j >= 0 && distance[j] == FLT_MAX && accept( j ) ) { distance[j] = next; queue.push_back( j ); }
        }
    };
    std::vector<float> distance( all, FLT_MAX );
    for ( size_t i = 0; i < all; ++i ) if ( !seen[i] && Bank[i] > kOpenWater ) {
        grow( i, [&]( int j ) { return Bank[j] > kOpenWater; } );
        const bool isSea = std::any_of( body.begin(), body.end(), [&]( int j ) { return BlockWater[static_cast<size_t>( Z[j] / kBlock ) * BlocksX + X[j] / kBlock] == WATER_SEA; } );
        if ( isSea ) for ( int j : body ) distance[j] = 0.0f;
    }
    spread( distance, kOpenWater + 1.0f, []( int ) { return true; } );
    for ( size_t i = 0; i < all; ++i ) sea[i] = distance[i] != FLT_MAX;

    // Water that hardly falls stands still
    std::fill( seen.begin(), seen.end(), 0 );
    for ( size_t s = 0; s < all; ++s ) {
        if ( seen[s] || sea[s] ) continue;
        grow( s, [&]( int j ) { return !sea[j]; } );
        float lo = FLT_MAX, hi = -FLT_MAX;
        bool coast = false;
        for ( int i : body ) {
            lo = std::min( lo, Height[i] );
            hi = std::max( hi, Height[i] );
            for ( int j : Next[i] ) coast |= j >= 0 && sea[j];
        }
        if ( hi - lo < ( coast ? kSpringRise : kMinDrop ) ) for ( int i : body ) keep[i] = 0;
    }
    for ( size_t i = 0; i < all; ++i ) distance[i] = keep[i] && !sea[i] ? 0.0f : FLT_MAX;
    spread( distance, kSeaReach, [&]( int j ) { return sea[j] != 0; } );
    std::vector<uint8_t> seaOf;
    for ( size_t i = 0; i < all; ++i ) {
        keep[i] = distance[i] != FLT_MAX;
        if ( keep[i] ) seaOf.push_back( sea[i] );
    }
    collect( &keep );   // keeps the order
    Blocks.clear();
    IsSea.swap( seaOf );
    measureBanks();
}

/** The surface's peaks (or hollows) that stand out by enough: each as the level cells around it. */
void Baker::Impl::FindExtrema( bool maxima, std::vector<std::vector<int>>& out ) const {
    const int n = static_cast<int>( X.size() );
    const float sign = maxima ? 1.0f : -1.0f;
    std::vector<int> order( n ), peak( n, -1 );
    std::iota( order.begin(), order.end(), 0 );
    std::sort( order.begin(), order.end(), [&]( int a, int b ) { return sign * Height[a] > sign * Height[b]; } );
    UnionFind uf( n );
    std::vector<int> peaks;
    std::vector<uint8_t> done( n, 0 );
    for ( int i : order ) {
        done[i] = 1;
        peak[i] = i;
        for ( int j : Next[i] ) {
            if ( j < 0 || !done[j] ) continue;
            int a = uf.Find( i ), b = uf.Find( j );
            if ( a == b ) continue;
            if ( sign * Height[peak[a]] < sign * Height[peak[b]] ) std::swap( a, b );
            if ( sign * ( Height[peak[b]] - Height[i] ) >= ( maxima ? kSpringRise : kDrainDepth ) ) peaks.push_back( peak[b] );   // the lower one ends here
            uf.Parent[b] = a;
        }
    }
    for ( int i = 0; i < n; ++i ) if ( uf.Find( i ) == i ) peaks.push_back( peak[i] );   // the highest of each water body
    std::fill( done.begin(), done.end(), 0 );
    for ( int p : peaks ) {
        if ( IsSea[p] || done[p] ) continue;
        std::vector<int> cells{ p };
        done[p] = 1;
        for ( size_t h = 0; h < cells.size(); ++h ) for ( int j : Next[cells[h]] ) if ( j >= 0 && !done[j] && std::abs( Height[j] - Height[p] ) <= kPlateau ) { done[j] = 1; cells.push_back( j ); }
        out.push_back( std::move( cells ) );
    }
}

std::unique_ptr<Field> Baker::Impl::Solve() {
    BuildCells();
    const int n = static_cast<int>( X.size() );
    if ( n == 0 ) return nullptr;
    if ( n > kMaxFlowCells ) {
        Problem = "too much flowing water";
        return nullptr;
    }

    std::vector<std::vector<int>> springs, drains;
    FindExtrema( true, springs );
    FindExtrema( false, drains );

    // Conductance: deep water away from the banks carries the current
    std::vector<float> carry( n ), leak( n, 0.0f ), source( n, 0.0f ), level( n, FLT_MAX );
    for ( int i = 0; i < n; ++i ) {
        const float depth = std::clamp( Depth[i], 30.0f, 300.0f ) / 100.0f;
        carry[i] = std::pow( depth, 5.0f / 3.0f ) * std::min( Bank[i] / 3.0f, 1.0f );
    }
    std::vector<std::array<float, 2>> k( n, { 0.0f, 0.0f } );
    for ( int i = 0; i < n; ++i ) for ( int e = 0; e < 2; ++e ) if ( const int j = Next[i][e]; j >= 0 ) k[i][e] = 2.0f * carry[i] * carry[j] / ( carry[i] + carry[j] );
    // A spring rises over its level stretch, most of it at the far end from where the water leaves
    auto addSpring = [&]( const std::vector<int>& cells ) {
        std::vector<int> queue;
        std::vector<float> distance( cells.size(), 0.0f );
        std::vector<std::pair<int, int>> local;   // cell -> position, sorted
        for ( size_t c = 0; c < cells.size(); ++c ) local.emplace_back( cells[c], static_cast<int>( c ) );
        std::sort( local.begin(), local.end() );
        auto find = [&]( int cell ) { const auto it = std::lower_bound( local.begin(), local.end(), std::pair( cell, -1 ) ); return it != local.end() && it->first == cell ? it->second : -1; };
        for ( size_t c = 0; c < cells.size(); ++c ) for ( int j : Next[cells[c]] ) if ( j >= 0 && distance[c] == 0.0f && Height[j] < Height[cells[c]] - 0.5f && find( j ) < 0 ) { distance[c] = 1.0f; queue.push_back( static_cast<int>( c ) ); }
        for ( size_t h = 0; h < queue.size(); ++h ) for ( int j : Next[cells[queue[h]]] ) if ( const int c = j >= 0 ? find( j ) : -1; c >= 0 && distance[c] == 0.0f ) { distance[c] = distance[queue[h]] + 1.0f; queue.push_back( c ); }
        double sum = 0.0;
        float width = 0.0f;
        for ( size_t c = 0; c < cells.size(); ++c ) { distance[c] = distance[c] * distance[c] + 1e-3f; sum += distance[c]; width = std::max( width, Bank[cells[c]] ); }
        const float strength = std::clamp( width * 2.0f, 3.0f, 16.0f );
        for ( size_t c = 0; c < cells.size(); ++c ) source[cells[c]] += static_cast<float>( strength * distance[c] / sum );
    };
    for ( const auto& cells : springs ) addSpring( cells );

    // Down the surface to the drains, over hollows filled up to where they spill: shows how much water each drain takes. With
    // that given, the solve below cannot send a river uphill to a drain that would be nearer.
    std::vector<int> drainOf( n, -1 ), order;
    std::vector<float> arrived;
    std::vector<int> turn( n, -1 );
    {
        struct Entry { float Level; int Turn, Cell; bool operator>( const Entry& o ) const { return Level != o.Level ? Level > o.Level : Turn > o.Turn; } };
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
        int seas = static_cast<int>( drains.size() );
        for ( size_t d = 0; d < drains.size(); ++d ) for ( int i : drains[d] ) drainOf[i] = static_cast<int>( d );
        for ( int s = 0; s < n; ++s ) if ( IsSea[s] && drainOf[s] < 0 ) {   // each piece of sea is a drain too
            std::vector<int> cells{ s };
            drainOf[s] = seas;
            for ( size_t h = 0; h < cells.size(); ++h ) for ( int j : Next[cells[h]] ) if ( j >= 0 && IsSea[j] && drainOf[j] < 0 ) { drainOf[j] = seas; cells.push_back( j ); }
            drains.push_back( std::move( cells ) );
            ++seas;
        }
        int pushed = 0;
        std::vector<uint8_t> queued( n, 0 );
        for ( int i = 0; i < n; ++i ) if ( drainOf[i] >= 0 ) { queued[i] = 1; open.push( { Height[i], pushed++, i } ); }
        order.reserve( n );
        while ( !open.empty() ) {
            const Entry at = open.top();
            open.pop();
            turn[at.Cell] = static_cast<int>( order.size() );
            order.push_back( at.Cell );
            for ( int j : Next[at.Cell] ) if ( j >= 0 && !queued[j] ) { queued[j] = 1; open.push( { std::max( Height[j], at.Level ), pushed++, j } ); }
        }
    }
    auto route = [&]() {
        arrived = source;
        for ( size_t o = order.size(); o-- > 0; ) {
            const int i = order[o];
            if ( drainOf[i] >= 0 || arrived[i] <= 0.0f ) continue;
            float share[4] = {}, sum = 0.0f;
            for ( int e = 0; e < 4; ++e ) if ( const int j = Next[i][e]; j >= 0 && turn[j] < turn[i] ) sum += share[e] = carry[j];
            if ( sum > 0.0f ) for ( int e = 0; e < 4; ++e ) if ( share[e] > 0.0f ) arrived[Next[i][e]] += arrived[i] * share[e] / sum;
        }
    };
    route();
    const std::vector<float> running = arrived;
    std::vector<std::vector<int>> humps;
    // A long way down that no water reaches starts behind a hump too low for a spring: it gets one after all
    for ( int round = 0; round < 3; ++round ) {
        std::vector<int> wet( n, -1 ), queue;
        for ( int i = 0; i < n; ++i ) if ( arrived[i] > 1e-5f || IsSea[i] ) { wet[i] = 0; queue.push_back( i ); }
        for ( size_t h = 0; h < queue.size(); ++h ) if ( wet[queue[h]] < kDryDistance )
            for ( int j : Next[queue[h]] ) if ( j >= 0 && wet[j] < 0 ) { wet[j] = wet[queue[h]] + 1; queue.push_back( j ); }
        bool added = false;
        for ( int s = 0; s < n; ++s ) {
            if ( wet[s] >= 0 ) continue;
            std::vector<int> dry{ s };
            wet[s] = 0;
            int highest = s, lowest = s;
            for ( size_t h = 0; h < dry.size(); ++h ) {
                if ( Height[dry[h]] > Height[highest] ) highest = dry[h];
                if ( Height[dry[h]] < Height[lowest] ) lowest = dry[h];
                for ( int j : Next[dry[h]] ) if ( j >= 0 && wet[j] < 0 ) { wet[j] = 0; dry.push_back( j ); }
            }
            if ( Height[highest] - Height[lowest] < kSpringRise || dry.size() < kDryCells ) continue;
            std::erase_if( dry, [&]( int i ) { return Height[i] < Height[highest] - kPlateau; } );
            addSpring( dry );
            humps.push_back( std::move( dry ) );
            added = true;
        }
        if ( !added ) break;
        route();
    }
    // How much each drain takes is settled now. Behind most of those humps lies running water, which is what spills over them.
    for ( const auto& cells : humps ) {
        std::vector<int> queue = cells, distance( n, -1 ), pool;
        for ( int i : cells ) distance[i] = 0;
        int nearest = kHumpReach;
        for ( size_t h = 0; h < queue.size(); ++h ) {
            const int i = queue[h];
            if ( distance[i] > nearest + kHumpPool ) break;
            if ( running[i] > 1e-5f && Height[i] > Height[cells[0]] - kSpringRise ) { nearest = std::min( nearest, distance[i] ); pool.push_back( i ); }
            for ( int j : Next[i] ) if ( j >= 0 && distance[j] < 0 ) { distance[j] = distance[i] + 1; queue.push_back( j ); }
        }
        if ( pool.empty() ) continue;
        double moved = 0.0, weights = 0.0;
        for ( int i : cells ) { moved += source[i]; source[i] = 0.0f; }
        for ( int i : pool ) weights += carry[i];
        for ( int i : pool ) source[i] += static_cast<float>( moved * carry[i] / weights );
    }
    for ( const auto& cells : drains ) {   // taken up over some way in from the mouths
        double total = 0.0, weights = 0.0;
        for ( int i : cells ) total += arrived[i];
        if ( total <= 1e-6 ) continue;
        std::vector<int> queue;
        for ( int i : cells ) if ( arrived[i] > total * 1e-4 ) { level[i] = 0.0f; queue.push_back( i ); }
        for ( size_t h = 0; h < queue.size(); ++h ) if ( const float next = level[queue[h]] + 1.0f; next < kDrainLength )
            for ( int j : Next[queue[h]] ) if ( j >= 0 && level[j] == FLT_MAX && drainOf[j] == drainOf[queue[h]] ) { level[j] = next; queue.push_back( j ); }
        for ( int i : queue ) weights += carry[i] * ( 1.0f - level[i] / kDrainLength );
        for ( int i : queue ) source[i] -= static_cast<float>( total * carry[i] * ( 1.0f - level[i] / kDrainLength ) / weights );
    }

    UnionFind bodies( n );
    for ( int i = 0; i < n; ++i ) for ( int e = 0; e < 2; ++e ) if ( Next[i][e] >= 0 ) bodies.Parent[bodies.Find( i )] = bodies.Find( Next[i][e] );
    for ( int i = 0; i < n; ++i ) if ( bodies.Find( i ) == i ) leak[i] = carry[i];   // fixes the potential's level; no water goes there
    std::vector<double> potential( n, 0.0 );
    {
        NetworkSolver solver( Next, k, leak, X, Z );
        const double error = solver.Solve( source, potential, kTolerance, 400 );
#ifdef RIVER_FLOW_LAB
        printf( "  %d cells, %zu springs, %zu drains, %d iterations, error %.2g\n", n, springs.size() + humps.size(), drains.size(), solver.Iterations, error );
#endif
        if ( !( error < kGoodEnough ) ) {
            Problem = "the current could not be solved";
            return nullptr;
        }
    }

    // Discharge per metre of width. The network shares the water out by resistance, which starves long rivers: every reach is
    // brought to the usual strength, keeping what differs within it (narrows, still corners).
    std::vector<float> qx( n ), qz( n );
    auto flux = [&]( int i, int e ) { const int j = Next[i][e]; return j < 0 ? 0.0f : static_cast<float>( k[i][e] * ( potential[i] - potential[j] ) ); };
    for ( int i = 0; i < n; ++i ) {
        qx[i] = 0.5f * ( flux( i, 0 ) + ( Next[i][2] >= 0 ? flux( Next[i][2], 0 ) : 0.0f ) );
        qz[i] = 0.5f * ( flux( i, 1 ) + ( Next[i][3] >= 0 ? flux( Next[i][3], 1 ) : 0.0f ) );
    }
    UnionFind blocks( n );
    for ( int i = 0; i < n; ++i ) for ( int e = 0; e < 2; ++e ) if ( const int j = Next[i][e]; j >= 0 ) {
        if ( X[i] / kReachBlock == X[j] / kReachBlock && Z[i] / kReachBlock == Z[j] / kReachBlock ) blocks.Parent[blocks.Find( i )] = blocks.Find( j );
    }
    std::vector<std::array<double, 2>> sums( n, { 0.0, 0.0 } ), mixed;
    std::vector<uint64_t> links;
    for ( int i = 0; i < n; ++i ) {
        const double q = std::hypot( qx[i], qz[i] );
        auto& sum = sums[blocks.Find( i )];
        sum[0] += q;
        sum[1] += q * q;
        for ( int e = 0; e < 2; ++e ) if ( const int j = Next[i][e]; j >= 0 && blocks.Find( i ) != blocks.Find( j ) ) {
            const uint64_t a = blocks.Find( i ), b = blocks.Find( j );
            links.push_back( std::min( a, b ) << 32 | std::max( a, b ) );
        }
    }
    std::sort( links.begin(), links.end() );
    links.erase( std::unique( links.begin(), links.end() ), links.end() );
    for ( int pass = 0; pass < kReachPasses; ++pass ) {
        mixed = sums;
        for ( uint64_t link : links ) for ( int c = 0; c < 2; ++c ) {
            const auto a = static_cast<uint32_t>( link >> 32 ), b = static_cast<uint32_t>( link );
            mixed[a][c] += 0.5 * sums[b][c];
            mixed[b][c] += 0.5 * sums[a][c];
        }
        sums.swap( mixed );
    }
    std::vector<float> reach( n ), evened( n );
    for ( int i = 0; i < n; ++i ) {
        const auto& sum = sums[blocks.Find( i )];
        reach[i] = sum[0] > 0.0 ? static_cast<float>( sum[1] / sum[0] ) : 0.0f;
    }
    for ( int pass = 0; pass < kReachBlock; ++pass ) {   // no steps between the blocks
        for ( int i = 0; i < n; ++i ) {
            float sum = reach[i], w = 1.0f;
            for ( int e = 0; e < 4; ++e ) if ( const int j = Next[i][e]; j >= 0 ) { sum += reach[j]; w += 1.0f; }
            evened[i] = sum / w;
        }
        reach.swap( evened );
    }
    int rivers = 0;
    std::vector<uint8_t> counted( n, 0 );
    for ( int i = 0; i < n; ++i ) {
        const float faint = kFaintFlow * 0.5f;   // springs feed about half a unit through every cell of width
        const float scale = kUnitDischarge / ( reach[i] + faint );
        qx[i] *= scale;
        qz[i] *= scale;
        if ( uint8_t& c = counted[bodies.Find( i )]; !c && reach[i] > 0.1f ) { c = 1; ++rivers; }
    }

    // Speed: the depth in still reaches, Manning's formula where the bed falls
    std::vector<float> vx( n ), vz( n ), white( n, 0.0f ), froude( n, 0.0f );
    auto along = [&]( int i, float dx, float dz, int steps ) {
        for ( int s = 0; s < steps; ++s ) {
            const int e = std::abs( dx ) > std::abs( dz ) ? ( dx > 0.0f ? 0 : 2 ) : ( dz > 0.0f ? 1 : 3 );
            if ( Next[i][e] < 0 ) break;
            i = Next[i][e];
        }
        return i;
    };
    for ( int i = 0; i < n; ++i ) {
        const float q = std::hypot( qx[i], qz[i] );
        if ( q < 1e-5f ) continue;
        const int up = along( i, -qx[i], -qz[i], 3 ), down = along( i, qx[i], qz[i], 3 );
        const float run = std::max( std::hypot( static_cast<float>( X[up] - X[down] ), static_cast<float>( Z[up] - Z[down] ) ), 1.0f ) * Cell;
        const float slope = std::clamp( ( Height[up] - Height[down] ) / run, 0.0f, 0.7f );
        const float still = q / ( std::clamp( Depth[i], 40.0f, 250.0f ) / 100.0f );
        const float falling = std::pow( q, 0.4f ) * std::pow( slope, 0.3f ) / std::pow( kManning, 0.6f );
        // Where the texture itself runs fast, its maker meant rapids
        const float scroll = std::hypot( ScrollX[i], ScrollZ[i] ) / 100.0f;
        const float meant = Smooth( 2.0f, 5.0f, scroll ) * std::min( scroll * 0.4f, kMaxSpeed ) * std::min( q / ( 0.5f * kUnitDischarge ), 1.0f );
        const float speed = std::min( std::max( std::sqrt( still * still + falling * falling ), meant ), kMaxSpeed );
        froude[i] = speed / std::sqrt( kGravity * std::max( q / speed, 0.02f ) );
        const float bank = 0.35f + 0.65f * std::min( Bank[i] / 4.0f, 1.0f );
        vx[i] = qx[i] / q * speed * bank * 100.0f;
        vz[i] = qz[i] / q * speed * bank * 100.0f;
    }
    std::vector<float> smoothX( n ), smoothZ( n );
    for ( int pass = 0; pass < 2; ++pass ) {
        for ( int i = 0; i < n; ++i ) {
            float x = vx[i] * 2.0f, z = vz[i] * 2.0f, w = 2.0f;
            for ( int j : Next[i] ) if ( j >= 0 ) { x += vx[j]; z += vz[j]; w += 1.0f; }
            smoothX[i] = x / w;
            smoothZ[i] = z / w;
        }
        vx.swap( smoothX );
        vz.swap( smoothZ );
    }

    // White water: made in rapids and under falls, carried on by the current until it fades. Falling potential orders the cells.
    order.resize( n );
    std::iota( order.begin(), order.end(), 0 );
    std::sort( order.begin(), order.end(), [&]( int a, int b ) { return potential[a] > potential[b]; } );
    for ( int i : order ) {
        const float speed = std::hypot( vx[i], vz[i] );
        if ( speed < kMinSpeedOut ) continue;
        float made = Smooth( 1.4f, 3.4f, froude[i] ) * Smooth( 40.0f, 160.0f, speed );
        if ( IsFall[i] ) made = 1.0f;
        float carried = 0.0f, inflow = 0.0f;
        for ( int e = 0; e < 4; ++e ) {
            const int j = Next[i][e];
            if ( j < 0 ) continue;
            const float in = -( e < 2 ? flux( i, e ) : -flux( j, e - 2 ) );
            if ( in <= 0.0f ) continue;
            carried += in * white[j];
            inflow += in;
        }
        if ( inflow > 0.0f ) carried *= std::exp( -Cell / ( speed * kFoamLife ) ) / inflow;
        white[i] = std::max( made, carried );
    }

    auto field = Pack( vx, vz, white );
    if ( field ) field->Rivers = rivers;
    return field;
}

std::unique_ptr<Field> Baker::Impl::Pack( const std::vector<float>& vx, const std::vector<float>& vz, const std::vector<float>& white ) const {
    auto field = std::make_unique<Field>();
    field->MinX = MinX;
    field->MinZ = MinZ;
    field->Cell = Cell;
    field->GridWidth = ( Width() + kTileCells - 1 ) / kTileCells;
    field->GridHeight = ( Depths() + kTileCells - 1 ) / kTileCells;
    const size_t gridCount = static_cast<size_t>( field->GridWidth ) * field->GridHeight;

    std::vector<int> tileOf( gridCount, -1 );
    std::vector<int> tiles;
    for ( size_t i = 0; i < X.size(); ++i ) {
        const float speed = std::hypot( vx[i], vz[i] );
        if ( speed < kMinSpeedOut ) continue;
        ++field->FlowingCells;
        field->MaxSpeed = std::max( field->MaxSpeed, speed );
        // The cell and its neighbours: a bank's smear may reach into the next tile
        for ( int dz = -1; dz <= 1; ++dz ) for ( int dx = -1; dx <= 1; ++dx ) {
            const int tx = std::clamp( X[i] + dx, 0, Width() - 1 ) / kTileCells, tz = std::clamp( Z[i] + dz, 0, Depths() - 1 ) / kTileCells;
            const size_t g = static_cast<size_t>( tz ) * field->GridWidth + tx;
            if ( tileOf[g] < 0 ) { tileOf[g] = static_cast<int>( tiles.size() ); tiles.push_back( static_cast<int>( g ) ); }
        }
    }
    if ( tiles.empty() ) return nullptr;
    field->Tiles = static_cast<int>( tiles.size() );

    const int perRow = std::clamp( static_cast<int>( std::ceil( std::sqrt( static_cast<float>( tiles.size() ) ) ) ), 4, 64 );
    field->Width = perRow * kTileTexels;
    // Whole tiles high: a half float holds multiples of 32 exactly up to 65504
    const int directoryRows = static_cast<int>( ( gridCount + field->Width - 1 ) / field->Width + kTileTexels - 1 ) / kTileTexels * kTileTexels;
    field->Height = directoryRows + ( ( field->Tiles + perRow - 1 ) / perRow ) * kTileTexels;
    field->Texels.assign( static_cast<size_t>( field->Width ) * field->Height * 4, 0 );
    const uint16_t none = ToHalf( -1.0f );
    for ( size_t g = 0; g < gridCount; ++g ) {
        const int t = tileOf[g];
        uint16_t* texel = &field->Texels[g * 4];
        texel[0] = t < 0 ? none : ToHalf( static_cast<float>( ( t % perRow ) * kTileTexels ) );
        texel[1] = t < 0 ? none : ToHalf( static_cast<float>( directoryRows + ( t / perRow ) * kTileTexels ) );
    }

    // Tiles with their border: scatter the cells, then let the current reach two cells into the banks
    struct Texel { float X = 0.0f, Z = 0.0f, Y = 0.0f, White = 0.0f, Weight = 0.0f; };
    constexpr int kPad = 3, kSide = kTileCells + 2 * kPad;
    std::vector<std::vector<int>> cellsOf( tiles.size() );
    for ( size_t i = 0; i < X.size(); ++i ) {
        for ( int tz = std::max( ( Z[i] - kPad ), 0 ) / kTileCells; tz <= std::min( ( Z[i] + kPad ) / kTileCells, field->GridHeight - 1 ); ++tz )
            for ( int tx = std::max( ( X[i] - kPad ), 0 ) / kTileCells; tx <= std::min( ( X[i] + kPad ) / kTileCells, field->GridWidth - 1 ); ++tx )
                if ( const int t = tileOf[static_cast<size_t>( tz ) * field->GridWidth + tx]; t >= 0 ) cellsOf[t].push_back( static_cast<int>( i ) );
    }
    std::vector<Texel> tile( kSide * kSide ), grown;
    for ( size_t t = 0; t < tiles.size(); ++t ) {
        std::fill( tile.begin(), tile.end(), Texel() );
        const int x0 = ( tiles[t] % field->GridWidth ) * kTileCells - kPad, z0 = ( tiles[t] / field->GridWidth ) * kTileCells - kPad;
        for ( int i : cellsOf[t] ) tile[static_cast<size_t>( Z[i] - z0 ) * kSide + ( X[i] - x0 )] = { vx[i], vz[i], Height[i], white[i], 1.0f };
        for ( int pass = 0; pass < 2; ++pass ) {
            grown = tile;
            for ( int z = 0; z < kSide; ++z ) for ( int x = 0; x < kSide; ++x ) {
                if ( tile[z * kSide + x].Weight > 0.0f ) continue;
                Texel sum;
                for ( int dz = -1; dz <= 1; ++dz ) for ( int dx = -1; dx <= 1; ++dx ) {
                    if ( x + dx < 0 || z + dz < 0 || x + dx >= kSide || z + dz >= kSide ) continue;
                    const Texel& s = tile[( z + dz ) * kSide + x + dx];
                    if ( s.Weight <= 0.0f ) continue;
                    sum.X += s.X; sum.Z += s.Z; sum.Y += s.Y; sum.White += s.White; sum.Weight += 1.0f;
                }
                if ( sum.Weight > 0.0f ) grown[z * kSide + x] = { sum.X / sum.Weight, sum.Z / sum.Weight, sum.Y / sum.Weight, sum.White / sum.Weight, 1.0f };
            }
            tile.swap( grown );
        }
        const int px = ( static_cast<int>( t ) % perRow ) * kTileTexels, pz = directoryRows + ( static_cast<int>( t ) / perRow ) * kTileTexels;
        for ( int z = 0; z < kTileTexels; ++z ) for ( int x = 0; x < kTileTexels; ++x ) {
            const Texel& s = tile[( z + kPad - 1 ) * kSide + x + kPad - 1];
            uint16_t* texel = &field->Texels[( static_cast<size_t>( pz + z ) * field->Width + px + x ) * 4];
            texel[0] = ToHalf( s.X );
            texel[1] = ToHalf( s.Z );
            texel[2] = ToHalf( s.Y );
            texel[3] = ToHalf( s.White );
        }
    }
    return field;
}
}
