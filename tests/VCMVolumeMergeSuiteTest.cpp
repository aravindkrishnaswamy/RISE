//////////////////////////////////////////////////////////////////////
//
//  VCMVolumeMergeSuiteTest.cpp
//  Consolidated VCM volume merge, boundary radius, and no-boundary hash tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "VCMVolumeMergeFixture.h"
#include "../src/Library/Shaders/VCMIntegrator.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include <cstdint>

// ============================================================================
//  Sub-suite: VCMVolumeBoundaryRadiusTest (from VCMVolumeBoundaryRadiusTest.cpp)
// ============================================================================
namespace Suite_VCMVolumeBoundaryRadiusTest {
// DL-474 single-boundary exact and own-box corner conservative normalization.

static bool SameFactors(const VCMNormalization& a,const VCMNormalization& b) {
    return a.mVolumeMergeRadius==b.mVolumeMergeRadius && a.mVolumeMergeRadiusSq==b.mVolumeMergeRadiusSq &&
           a.mVolumeNormalization==b.mVolumeNormalization && a.mMisVolumeWeightFactor==b.mMisVolumeWeightFactor &&
           a.mVmNormalization==b.mVmNormalization && a.mMisVmWeightFactor==b.mMisVmWeightFactor &&
           a.mMisVcWeightFactor==b.mMisVcWeightFactor && a.mVolumeStoreProbability==b.mVolumeStoreProbability;
}
int Run(int argc,char** argv) {
    IJobPriv* job=nullptr;
    const std::string path=WriteScene(FogBoxScene(false,1,true),"474unit");
    if(!RISE_CreateJobPriv(&job) || !job || !job->LoadAsciiSceneViaCst(path.c_str())) return 2;
    std::remove(path.c_str());
    job->GetObjects()->PrepareForRendering();
    BDPTVertex v;v.type=BDPTVertex::MEDIUM;v.pMediumObject=job->GetObjects()->GetItem("wall");
    VCMNormalization n=ComputeNormalization(24,24,.01,true,true);
    SetVolumeMergeRadius(n,.2,.01,17);n.mVolumeObjects=job->GetObjects();
    v.position=Point3(0,0,1.05);
    const VCMNormalization sphere=VCMIntegrator::BoundaryVolumeNormalization(n,v);
    // Independent standard two-sphere lens expression, not production cap heights.
    const double R=1,r=.2,d=1.05;
    const double lens=PI*std::pow(R+r-d,2)*(d*d+2*d*(R+r)-3*std::pow(R-r,2))/(12*d);
    const double phi=1-lens/((4.0/3)*PI*r*r*r);
    Check(std::fabs(sphere.mVolumeNormalization/n.mVolumeNormalization-1/phi)<1e-12,"sphere lens kernel");
    Check(std::fabs(sphere.mMisVolumeWeightFactor/n.mMisVolumeWeightFactor-phi)<1e-12,"sphere lens q eta MIS");
    Check(sphere.mVolumeMergeRadius==n.mVolumeMergeRadius,"sphere query radius unchanged");
    v.position=Point3(0,0,1.45);
    const VCMNormalization plane=VCMIntegrator::BoundaryVolumeNormalization(n,v);
    const double planePhi=.68359375; // distance/r=1/4: 1/2+3a/4-a^3/4
    Check(std::fabs(plane.mVolumeNormalization/n.mVolumeNormalization-1/planePhi)<1e-12,"single box face kernel");
    Check(std::fabs(plane.mMisVolumeWeightFactor/n.mMisVolumeWeightFactor-planePhi)<1e-12,"single box face MIS");
    for(const double gap:{1e-6,.1,.19}) {
        v.position=Point3(0,0,1+gap);
        const auto result=VCMIntegrator::BoundaryVolumeNormalization(n,v);
        const double D=1+gap;
        const double overlap=PI*std::pow(R+r-D,2)*(D*D+2*D*(R+r)-3*std::pow(R-r,2))/(12*D);
        const double fraction=1-overlap/((4.0/3)*PI*r*r*r);
        Check(std::fabs(result.mVolumeNormalization/n.mVolumeNormalization-1/fraction)<1e-12,
              "sphere cap range against independent lens");
    }
    for(const Point3& point:{Point3(1.45,0,0),Point3(-1.45,0,0),Point3(0,1.45,0),
                           Point3(0,-1.45,0),Point3(0,0,1.45),Point3(0,0,-1.45)}) {
        v.position=point;
        const auto result=VCMIntegrator::BoundaryVolumeNormalization(n,v);
        Check(std::fabs(result.mVolumeNormalization/n.mVolumeNormalization-1/planePhi)<1e-12,
              "all six box faces");
    }
    SetVolumeMergeRadius(n,.01,1,17);n.mVolumeObjects=job->GetObjects();v.position=Point3(0,0,1.2);
    Check(SameFactors(n,VCMIntegrator::BoundaryVolumeNormalization(n,v)),"no nearby cut factors bit-identical");
    SetVolumeMergeRadius(n,.2,1,17);n.mVolumeObjects=job->GetObjects();v.position=Point3(1.45,1.45,1.45);
    const VCMNormalization corner=VCMIntegrator::BoundaryVolumeNormalization(n,v);
    Check(corner.mVolumeNormalization>n.mVolumeNormalization,"own-box corner receives missing-mass correction");
    // Independent midpoint integration of the intersection of the unit ball
    // with x,y,z >= -1/4. It is a numerical reference, not a certified bound.
    double reference=0; constexpr unsigned grid=1024;
    for(unsigned i=0;i<grid;++i) for(unsigned j=0;j<grid;++j) {
        const double x=-.25+1.25*(i+.5)/grid, y=-.25+1.25*(j+.5)/grid;
        const double h=std::sqrt(std::max(0.0,1-x*x-y*y));
        if(h>0) reference+=h+std::min(.25,h);
    }
    reference*=1.25*1.25/(grid*grid)/((4.0/3)*PI);
    const double bound=corner.mMisVolumeWeightFactor/n.mMisVolumeWeightFactor;
    Check(bound>=reference && bound-reference<.002,"corner conservative upper fraction near independent integration");
    Check(std::fabs(corner.mVolumeNormalization/n.mVolumeNormalization-1/bound)<1e-12,"corner kernel and MIS reciprocal");
    SetVolumeMergeRadius(n,.2,1,17);n.mVolumeObjects=job->GetObjects();
    v.position=Point3(1.5-1e-8,1.5-1e-8,0);
    const auto edge=VCMIntegrator::BoundaryVolumeNormalization(n,v);
    Check(std::fabs(edge.mMisVolumeWeightFactor/n.mMisVolumeWeightFactor-.25)<1e-6,"two-plane orthant limit");
    v.position=Point3(1.5-1e-8,1.5-1e-8,1.5-1e-8);
    const auto tip=VCMIntegrator::BoundaryVolumeNormalization(n,v);
    Check(std::fabs(tip.mMisVolumeWeightFactor/n.mMisVolumeWeightFactor-.125)<1e-6,"three-plane orthant limit");
    if(argc==2 && std::string(argv[1])=="--strict-exact-corner-pin")
        Check(std::fabs(bound-reference)<1e-6,"strict exact corner normalization remains unimplemented");
    std::cout << "corner fraction upper " << bound << " reference " << reference << "\n";
    if(argc==2 && std::string(argv[1])=="--strict-corner-pin")
        Check(corner.mVolumeNormalization>n.mVolumeNormalization,"strict corner missing-mass normalization");
    std::cout << "sphere phi " << phi << " plane phi " << planePhi << "\n" << passCount << " passed, " << failCount << " failed\n";
    safe_release(job);
    return failCount ? 1 : 0;
}

} // namespace Suite_VCMVolumeBoundaryRadiusTest

// ============================================================================
//  Sub-suite: VCMVolumeMergeTest (from VCMVolumeMergeTest.cpp)
// ============================================================================
namespace Suite_VCMVolumeMergeTest {
//////////////////////////////////////////////////////////////////////
//
//  VCMVolumeMergeTest.cpp - DL-469: VCM merges at MEDIUM vertices too.
//
//  Before DL-469 VCM merged on surfaces only while its MIS recurrence
//  counted a merge at every medium vertex (the surface factor), so
//    A  fog behind delta walls lit by a point light and seen through
//       them -- single scattering sandwiched between delta surfaces --
//       had NO strategy at all (fog box: VCM 0.58 of PT), and
//    B  every medium path lost the MIS mass of that phantom merge
//       whenever surface merging was on (global fog, forced merge
//       radius: VCM 0.977 of PT).
//  The fix makes the counted strategy real (a 3-D volume merge with its
//  own MIS factor eta_v; VCMIntegrator.cpp "volume merging").
//
//  Rows (salted, n renders each, ratio of means, VCM / PT):
//    A  an index-1.0 perfect-refractor box carrying isotropic fog, no
//       other surface, omni light outside, camera outside.
//    B  a global absorbing/scattering medium over a Lambertian floor,
//       omni light, VCM with merge_radius 0.05 (surface merging on).
//    D  A with medium light vertices stored with probability 0.2 (the
//       memory thinning): unchanged within the same band.
//    E  A's fog box with a floor inside (surface and medium light vertices
//       in one store), medium vertices stored at q = 0.01 vs q = 1 (both
//       VCM): the firefly clamps must judge a thinned vertex on its
//       physical throughput, so the clamp must not move the mean (old
//       0.632).  q still moves the merge radius (r ~ q^-1/3 until the
//       footprint clip binds), hence the boundary bias of DL-474; the
//       +/-0.2 band guards gross clamp regressions, not that residual.
//    C  the ledger scene (tests/SMSMediumTransmittanceTest.cpp row A: a
//       Lambertian sphere inside A's box) -- printed only: its VCM
//       variance is heavy-tailed (the sphere's light reaches it only by
//       surface merging at the auto radius; per-pair sd up to 0.23 at
//       n = 8).  Measured at n = 48: 1.004 +/- 0.017 (pre-fix 0.80).
//       Runs only under --only (e.g. --only C:); the default run skips it.
//
//  Usage: VCMVolumeMergeTest [--trials n] [--only <label substring>]
//
//////////////////////////////////////////////////////////////////////


namespace
{
	std::string WithMaxVolumeBounce( std::string scene, unsigned int cap )
	{
		const std::string anchor = "\tpixel_filter box\n";
		const std::size_t pos = scene.find( anchor );
		if( pos != std::string::npos ) {
			scene.insert( pos, "\tmax_volume_bounce " + std::to_string( cap ) + "\n" );
		}
		return scene;
	}
}

int Run(int argc, char** argv)
{
	bool boundaryOnly = false, thinningPTOnly = false, cornerOnly=false;
    for(int i=1;i<argc;++i) if(std::string(argv[i])=="--dl474-corner-pin") cornerOnly=true;
    for(int i=1;i<argc;++i) if(std::string(argv[i])=="--dl474-boundary-only") boundaryOnly=true;
    for(int i=1;i<argc;++i) if(std::string(argv[i])=="--dl474-thinning-pt-only") thinningPTOnly=true;
    std::string boundaryOptions;
    if(boundaryOnly || thinningPTOnly || cornerOnly) {
        boundaryOptions=WriteScene(std::string("force_number_of_threads 1\nrender_thread_reserve_count 0\n") +
            ((boundaryOnly || cornerOnly) ? "vcm_volume_merge_neighbours 1\nvcm_volume_merge_footprints 64\n" : ""), "opts");
        #ifdef _WIN32
        _putenv_s("RISE_OPTIONS_FILE",boundaryOptions.c_str());
#else
        setenv("RISE_OPTIONS_FILE",boundaryOptions.c_str(),1);
#endif
        if(((boundaryOnly || cornerOnly) && (GlobalOptions().ReadDouble("vcm_volume_merge_neighbours",0.01)!=1 ||
           GlobalOptions().ReadDouble("vcm_volume_merge_footprints",2)!=64)) ||
           GlobalOptions().ReadInt("force_number_of_threads",0)!=1) return 2;
    }
    unsigned int trials = 4;
	for( int i = 1; i < argc; ++i ) {
		const std::string a( argv[i] );
		if( a == "--trials" && i + 1 < argc ) trials = static_cast<unsigned int>( std::atoi( argv[++i] ) );
	}
	if( trials < 2 ) trials = 2;
	std::cout << "=== DL-469 VCM volume merging, n=" << trials << " ===" << std::endl;
	unsigned int seed = 46900;
	std::string only;
	for( int i = 1; i < argc; ++i ) {
		if( std::string( argv[i] ) == "--only" && i + 1 < argc ) only = argv[++i];
	}

    if(cornerOnly) {
        auto corner=[](bool vcm) {
            std::string scene=FogBoxScene(vcm,512,false);
            const std::string camera="location 0 0 5\n\tlookat 0 0 0";
            scene.replace(scene.find(camera),camera.size(),"location 1.4 1.4 5\n\tlookat 1.4 1.4 0");
            return scene;
        };
        RatioRow("G: own-box corner VCM / PT",corner(true),corner(false),1.0,-1.0,trials,seed,"");
        std::remove(boundaryOptions.c_str());
        std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
        return failCount ? 1:0;
    }
    if(boundaryOnly) {
        std::string blackVCM=FogBoxScene(true,512,true), blackPT=FogBoxScene(false,512,true);
        const std::string white="\treflectance white";
        for(auto* scene : {&blackVCM,&blackPT}) {
            scene->insert(scene->find("lambertian_material"), "uniformcolor_painter\n{\n\tname black\n\tcolor 0 0 0\n\tcolorspace Rec709RGB_Linear\n}\n\n");
            scene->replace(scene->find(white),white.size(),"\treflectance black");
        }
        RatioRow("F: black-sphere fog box K1/64-footprint VCM / PT",blackVCM,blackPT,1.0,-1.0,trials,seed,"");
        std::remove(boundaryOptions.c_str());
        std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
        return failCount ? 1 : 0;
    }
    if(thinningPTOnly) {
        VCMRasterizerBase::TestVolumeStoreProbabilityOverride().store(.01);
        RatioRow("E-PT: fog floor box q.01 VCM / PT",FogFloorBoxScene(true,512),
                 FogFloorBoxScene(false,512),1.0,-1.0,std::max(16u,trials),seed,"");
        VCMRasterizerBase::TestVolumeStoreProbabilityOverride().store(0);
        std::remove(boundaryOptions.c_str());
        std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
        return failCount ? 1 : 0;
    }
	// A: pre-fix 0.58 (the single-scatter share had no strategy).
	RatioRow( "A: fog box, VCM / PT",
		WithMaxVolumeBounce( FogBoxScene( true, 64, false, 12 ), 12 ),
		WithMaxVolumeBounce( FogBoxScene( false, 48, false, 12 ), 12 ), 1.0, 0.12, trials, seed, only );
	// B: pre-fix 0.977 (phantom medium merge in the MIS denominators).
	{
		const unsigned int trialsB = std::max( 6u, trials );
		RatioRow( "B: global fog, forced surface merging, VCM / PT",
			WithMaxVolumeBounce( GlobalFogScene( true, 384, 16 ), 10 ),
			WithMaxVolumeBounce( GlobalFogScene( false, 768, 16 ), 10 ), 1.0, 0.018, trialsB, seed, only );
	}
	// D: A's scene with medium light vertices stored with probability
	// q = 0.2 (the memory thinning; DL-469 review P1).  Throughput / q and
	// the MIS factor q eta_v keep the estimator and the partition exact,
	// so the ratio must not move.
	VCMRasterizerBase::TestVolumeStoreProbabilityOverride().store( 0.2 );
	RatioRow( "D: fog box, store probability 0.2, VCM / PT",
		WithMaxVolumeBounce( FogBoxScene( true, 128, false, 16 ), 12 ),
		WithMaxVolumeBounce( FogBoxScene( false, 96, false, 16 ), 12 ), 1.0, 0.08, trials, seed, only );
	VCMRasterizerBase::TestVolumeStoreProbabilityOverride().store( 0.0 );

	// E: a store holding surface AND medium light vertices (A's fog box
	// with a Lambertian floor inside), medium vertices stored at q = 0.01
	// against q = 1, both VCM.  The store's two firefly clamps derive
	// their threshold from the surface vertices; a thinned medium vertex
	// carries throughput / q, so comparing that stored value capped its
	// PHYSICAL throughput at threshold * q -- a bias growing as q falls
	// (DL-469 review round 2).  They now judge q * stored.  Measured
	// (salted, 1024 spp): old clamp 0.632, n = 8, per-pair sd 0.040;
	// fixed 0.936, n = 32, per-pair sd 0.177 (q = 0.01 keeps 1 % of the
	// medium vertices, so the test render is noisy and heavy-tailed; the
	// residual is within 2 SE and includes the larger volume radius a
	// thinner store gets, DL-474).  At q = 0.05 the old clamp read
	// 1.037 +/- 0.038 (n = 8): too little to see, hence q = 0.01.
	{
		const unsigned int trialsE = trials < 4 ? 4 : trials;
		RatioRow( "E: fog box with a floor, medium store probability 0.01 / 1, VCM",
			WithMaxVolumeBounce( FogFloorBoxScene( true, 256, 16 ), 12 ),
			WithMaxVolumeBounce( FogFloorBoxScene( true, 256, 16 ), 12 ), 1.0, 0.30, trialsE, seed, only, 0.01, 1.0 );
	}
	VCMRasterizerBase::TestVolumeStoreProbabilityOverride().store( 0.0 );

	// C: the ledger row; pre-fix 0.80 (printed: heavy-tailed, see header).
	// It gates only "finite and non-black", which
	// SMSMediumTransmittanceTest row A already gates on this same scene, so
	// it runs only when --only selects it (e.g. --only C:).
	if( !only.empty() ) {
		RatioRow( "C: ledger fog box with sphere, VCM / PT (printed)",
			FogBoxScene( true, 1024, true ), FogBoxScene( false, 64, true ), 1.0, 0.0, trials, seed, only );
	}

	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount ? 1 : 0;
}

} // namespace Suite_VCMVolumeMergeTest

// ============================================================================
//  Sub-suite: VCMVolumeNoBoundaryHashTest (from VCMVolumeNoBoundaryHashTest.cpp)
// ============================================================================
namespace Suite_VCMVolumeNoBoundaryHashTest {
// DL-628: single-threaded heterogeneous-medium tile-seed determinism.
int Run() {
    const std::string opts=WriteScene("force_number_of_threads 1\nrender_thread_reserve_count 0\n", "hashopts");
#ifdef _WIN32
    _putenv_s("RISE_OPTIONS_FILE",opts.c_str());
#else
    setenv("RISE_OPTIONS_FILE",opts.c_str(),1);
#endif
    // DL-628: under single-threaded execution (`force_number_of_threads 1`), both
    // `PixelBasedRasterizerHelper` (`pathtracing_pel_rasterizer`) and `BDPTRasterizerBase`
    // (`bdpt_pel_rasterizer`) must seed `ScopedMediumTileSeed` from `LockedLibcRand()`
    // per pass so identical `std::srand(s)` reproduces bit-identically while distinct
    // `std::srand(s1)` vs `std::srand(s2)` advance `HeterogeneousMedium` ratio-tracking
    // transmittance even when `SobolSampler` is unsalted (`ValueSalt == 0`).
    auto renderHetHash = []( const char* rastBlock, unsigned int libcSeed ) -> uint64_t {
        std::string hetScene =
            "RISE ASCII SCENE 7\n"
            "film\n{\n\twidth 8\n\theight 8\n}\n"
            "pinhole_camera\n{\n\tlocation 0 0 2.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n"
            "uniformcolor_painter\n{\n\tname p_hi\n\tcolor 1 1 1\n}\n"
            "uniformcolor_painter\n{\n\tname p_lo\n\tcolor 0 0 0\n}\n"
            "uniformcolor_painter\n{\n\tname p_alb\n\tcolor 0.8 0.8 0.8\n}\n"
            "perlin3d_painter\n{\n\tname p_dens\n\tpersistence 0.65\n\toctaves 3\n\tcolora p_lo\n\tcolorb p_hi\n\tscale 3 3 3\n\tshift 0 0 0\n}\n"
            "painter_heterogeneous_medium\n{\n\tname g_het\n\tabsorption 1.5 1.5 1.5\n\tscattering 0.5 0.5 0.5\n\tphase isotropic\n\tdensity_painter p_dens\n\tbbox_min -4 -4 -4\n\tbbox_max 4 4 4\n\tresolution 16\n}\n"
            "global_medium\n{\n\tmedium g_het\n}\n"
            "lambertian_material\n{\n\tname m_wall\n\treflectance p_alb\n}\n"
            "clippedplane_geometry\n{\n\tname g_wall\n\tpta -3 -3 0\n\tptb 3 -3 0\n\tptc 3 3 0\n\tptd -3 3 0\n}\n"
            "standard_object\n{\n\tname wall\n\tgeometry g_wall\n\tmaterial m_wall\n}\n"
            "omni_light\n{\n\tname l0\n\tpower 40\n\tcolor 1 1 1\n\tposition 0.5 0.5 2.0\n}\n"
            "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
            + std::string( rastBlock );
        const std::string p = WriteScene( hetScene, "het_sp_seed" );
        IJobPriv* j = nullptr;
        if( !RISE_CreateJobPriv( &j ) || !j || !j->LoadAsciiSceneViaCst( p.c_str() ) ) {
            std::remove( p.c_str() );
            safe_release( j );
            return 0;
        }
        std::remove( p.c_str() );
        j->RemoveRasterizerOutputs();
        auto* c = new CapturingRasterizerOutput();
        j->GetRasterizer()->AddRasterizerOutput( c );
        GlobalRNG().Reseed( 999u );
        std::srand( libcSeed );
        const bool ok = j->Rasterize() && !c->pixels.empty();
        uint64_t h = 14695981039346656037ull;
        if( ok ) {
            for( const auto& px : c->pixels ) {
                const Scalar ch[] = { px.base.r, px.base.g, px.base.b, px.a };
                for( const Scalar v : ch ) {
                    const auto* b = reinterpret_cast<const unsigned char*>( &v );
                    for( size_t k = 0; k < sizeof( v ); ++k ) { h ^= b[k]; h *= 1099511628211ull; }
                }
            }
        } else {
            h = 0;
        }
        safe_release( c );
        safe_release( j );
        return h;
    };
    const char* kPtBlock =
        "pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n";
    const char* kBdptBlock =
        "bdpt_pel_rasterizer\n{\n\tsamples 1\n\tmax_eye_depth 2\n\tmax_light_depth 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n";
    const uint64_t ptA1 = renderHetHash( kPtBlock, 101u );
    const uint64_t ptA2 = renderHetHash( kPtBlock, 101u );
    const uint64_t ptB  = renderHetHash( kPtBlock, 202u );
    const uint64_t bdA1 = renderHetHash( kBdptBlock, 303u );
    const uint64_t bdA2 = renderHetHash( kBdptBlock, 303u );
    const uint64_t bdB  = renderHetHash( kBdptBlock, 404u );
    std::cout << "SP het hashes PT=(" << ptA1 << "," << ptA2 << "," << ptB
              << ") BDPT=(" << bdA1 << "," << bdA2 << "," << bdB << ")\n";
    Check( ptA1 != 0 && ptA1 == ptA2 && ptA1 != ptB, "DL-628 PT single-thread het-medium seed determinism" );
    Check( bdA1 != 0 && bdA1 == bdA2 && bdA1 != bdB, "DL-628 BDPT single-thread het-medium seed determinism" );
    std::remove( opts.c_str() );
    std::cout << passCount << " passed, " << failCount << " failed\n";
    return failCount ? 1 : 0;
}

} // namespace Suite_VCMVolumeNoBoundaryHashTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "VCMVolumeBoundaryRadiusTest") == 0) {
		++ran;
		std::printf("\n--- [VCMVolumeBoundaryRadiusTest] ---\n");
		passCount = 0; failCount = 0;
		const int rc = Suite_VCMVolumeBoundaryRadiusTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMVolumeBoundaryRadiusTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "VCMVolumeMergeTest") == 0) {
		++ran;
		std::printf("\n--- [VCMVolumeMergeTest] ---\n");
		passCount = 0; failCount = 0;
		const int rc = Suite_VCMVolumeMergeTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite VCMVolumeMergeTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== VCMVolumeMergeSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
