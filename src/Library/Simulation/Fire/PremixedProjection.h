//////////////////////////////////////////////////////////////////////
//
//  PremixedProjection.h - 3D analytic cut-cell geometry (volume
//  fractions alpha, face area fractions theta_x/y/z, wall normals &
//  heat/shear areas, small-cell conservative redistribution) and
//  Topology-Aware Multigrid-Preconditioned Conjugate Gradient (MGCG)
//  variable-density low-Mach pressure projection for RISE fire.premixed.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_PREMIXED_PROJECTION_H
#define RISE_PREMIXED_PROJECTION_H

#include <cstdint>
#include <functional>
#include <vector>

namespace RISE
{
	//! Domain boundary condition along each of the 6 box faces.
	enum class PremixedBoundaryKind : uint8_t
	{
		OpenOutflow = 0u,  //!< Dirichlet p' = 0, zero-gradient outflow / ambient entrainment
		SolidWall   = 1u,  //!< No-slip impermeable wall (u_n = 0, dp'/dn = 0)
		Symmetry    = 2u,  //!< Free-slip mirror plane (u_n = 0, dp'/dn = 0, zero scalar flux)
		Periodic    = 3u   //!< Periodic wrap-around (used by 3D planar flame validation)
	};

	//! Per-face inflow descriptor for resolved premixed port channels or planar inlets.
	struct PremixedInflowFace
	{
		uint8_t axis = 2u;        //!< 0 = X, 1 = Y, 2 = Z
		uint32_t i = 0u;          //!< Face x-index in [0..nx] (axis==0) or [0..nx-1]
		uint32_t j = 0u;          //!< Face y-index in [0..ny] (axis==1) or [0..ny-1]
		uint32_t k = 0u;          //!< Face z-index in [0..nz] (axis==2) or [0..nz-1]
		float velocityMPerS = 0.0f; //!< Prescribed signed normal velocity along +axis
		int8_t fluidSide = +1;    //!< +1 if fluid is at (i,j,k) on the +axis side, -1 if on -axis side
		uint16_t portId = 0u;     //!< Optional port index for per-slot diagnostics
	};

	//! Conservative redistribution target for tiny cut cells (0 < alpha < alphaMin).
	struct PremixedSmallCellRedist
	{
		uint32_t srcCell = 0u;
		uint8_t  numTargets = 0u;
		uint32_t dstCell[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
		float    weight[6]  = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
	};

	//! 3D Cartesian cut-cell geometry descriptor shared by CPU and Metal solvers.
	struct PremixedCutCellGrid
	{
		uint32_t nx = 0u;
		uint32_t ny = 0u;
		uint32_t nz = 0u;
		double dx = 0.0005;
		double originX = 0.0;
		double originY = 0.0;
		double originZ = 0.0;

		PremixedBoundaryKind bcXMin = PremixedBoundaryKind::OpenOutflow;
		PremixedBoundaryKind bcXMax = PremixedBoundaryKind::OpenOutflow;
		PremixedBoundaryKind bcYMin = PremixedBoundaryKind::OpenOutflow;
		PremixedBoundaryKind bcYMax = PremixedBoundaryKind::OpenOutflow;
		PremixedBoundaryKind bcZMin = PremixedBoundaryKind::SolidWall;
		PremixedBoundaryKind bcZMax = PremixedBoundaryKind::OpenOutflow;

		// Cell-centered cut-cell fields (size nx * ny * nz)
		std::vector<float> alpha;       //!< Fluid volume fraction in [0, 1] (0 = fully solid)
		std::vector<float> wallArea;    //!< Cut-wall surface area inside cell [m^2]
		std::vector<float> wallDist;    //!< Effective normal distance from cell centroid to wall [m]
		std::vector<float> wallNx;      //!< Unit wall normal x pointing solid -> fluid
		std::vector<float> wallNy;      //!< Unit wall normal y pointing solid -> fluid
		std::vector<float> wallNz;      //!< Unit wall normal z pointing solid -> fluid
		std::vector<float> wallTempK;   //!< Isothermal wall temperature [K] for cut/adjacent walls
		std::vector<float> solidDist;   //!< Signed distance to nearest solid wall [m] (for w_wall DTF damping)
		std::vector<uint8_t> cellFlags; //!< Bit 0: fluid (alpha > 0), Bit 1: adjacent to inflow

		// Face-centered open area fractions (0 = closed solid wall, 1 = open fluid face)
		std::vector<float> thetaX;      //!< Size (nx + 1) * ny * nz
		std::vector<float> thetaY;      //!< Size nx * (ny + 1) * nz
		std::vector<float> thetaZ;      //!< Size nx * ny * (nz + 1)

		// Per-face inflow flags (1 = Dirichlet inflow face, 0 = normal)
		std::vector<uint8_t> inflowMaskX;
		std::vector<uint8_t> inflowMaskY;
		std::vector<uint8_t> inflowMaskZ;
		std::vector<PremixedInflowFace> inflowFaces;

		// Small-cell conservative redistribution list (0 < alpha < 0.25)
		static constexpr float kSmallCellAlphaThreshold = 0.25f;
		std::vector<PremixedSmallCellRedist> smallCells;

		inline size_t NumCells() const { return static_cast<size_t>( nx ) * ny * nz; }
		inline size_t NumFacesX() const { return static_cast<size_t>( nx + 1u ) * ny * nz; }
		inline size_t NumFacesY() const { return static_cast<size_t>( nx ) * ( ny + 1u ) * nz; }
		inline size_t NumFacesZ() const { return static_cast<size_t>( nx ) * ny * ( nz + 1u ); }

		inline size_t CellIdx( uint32_t i, uint32_t j, uint32_t k ) const
		{
			return ( static_cast<size_t>( k ) * ny + j ) * nx + i;
		}
		inline size_t FaceXIdx( uint32_t i, uint32_t j, uint32_t k ) const
		{
			return ( static_cast<size_t>( k ) * ny + j ) * ( nx + 1u ) + i;
		}
		inline size_t FaceYIdx( uint32_t i, uint32_t j, uint32_t k ) const
		{
			return ( static_cast<size_t>( k ) * ( ny + 1u ) + j ) * nx + i;
		}
		inline size_t FaceZIdx( uint32_t i, uint32_t j, uint32_t k ) const
		{
			return ( static_cast<size_t>( k ) * ny + j ) * nx + i;
		}

		//! Initialize an all-fluid open grid (no interior solids).
		void InitializeOpen(
			uint32_t nxIn, uint32_t nyIn, uint32_t nzIn,
			double dxIn,
			double ox = 0.0, double oy = 0.0, double oz = 0.0 );

		//! Populate analytic cut-cell alpha, thetaX/Y/Z, wall areas, normals, solid distance,
		//! and small-cell redistribution from a signed distance function sdf(x, y, z)
		//! where sdf > 0 is fluid and sdf <= 0 is solid.
		void BuildFromSignedDistance(
			const std::function<double( double, double, double )>& sdfFluidPositive,
			const std::function<double( double, double, double )>& wallTempFn,
			uint32_t subSamples = 4u );

		//! Register inflow faces and stamp inflowMask / cellFlags.
		void SetInflowFaces( const std::vector<PremixedInflowFace>& faces );

		//! Rebuild small-cell redistribution list (called automatically by BuildFromSignedDistance).
		void BuildSmallCellRedistribution();
	};

	//! Diagnostics returned by Topology-Aware MGCG pressure projection.
	struct PremixedProjectionResult
	{
		bool converged = false;
		uint32_t iterations = 0u;
		uint32_t mgLevelsUsed = 1u;
		double initialResidualNorm = 0.0;
		double finalResidualNorm = 0.0;
		double relativeResidual = 0.0;
		double maxDivergenceAfter = 0.0;
	};

	//! Topology-Aware Multigrid-Preconditioned Conjugate Gradient (MGCG) variable-density
	//! cut-cell low-Mach pressure projection solver.
	//!
	//! Solves:
	//!   -div_h( (theta / rho_f) * grad_h p' ) = rhs
	//! where rhs = (div_h(theta * u*) - alpha * S_div) / dt,
	//! ensuring coarse MG levels NEVER bridge closed solid faces (theta == 0) and
	//! using symmetric Red-Black Gauss-Seidel V-cycle preconditioning inside outer PCG.
	class PremixedProjectionSolver
	{
	public:
		struct Options
		{
			bool useFP64 = false;
			uint32_t maxIterations = 40u;
			uint32_t maxMgLevels = 4u;
			uint32_t preSmoothSweeps = 2u;
			uint32_t postSmoothSweeps = 2u;
			uint32_t coarseSmoothSweeps = 24u;
			double relTolerance = 1e-5; //!< Use 1e-8 for fp64, 1e-5 for fp32
		};

		//! Solve the standalone cut-cell variable-density Poisson system A * p = rhs
		//! (with warm-start initial guess in `p`).
		static PremixedProjectionResult SolvePoisson(
			const PremixedCutCellGrid& grid,
			const float* cellRho,
			const double* rhs,
			double* p,
			const Options& opts );

		//! Full MAC velocity projection:
		//!   1. Build rhs = (div_h(theta * u*) - alpha * S_div) / dt
		//!   2. Solve -div_h((theta / rho_f) * grad_h p') = rhs via Topology-Aware MGCG
		//!   3. Update u <- u* - (dt / rho_f) * grad_h p' on all free open/cut faces
		static PremixedProjectionResult ProjectVelocity(
			const PremixedCutCellGrid& grid,
			const float* cellRho,
			const float* cellDivTarget,
			double dtS,
			float* uX,
			float* uY,
			float* uZ,
			float* pWarmStart,
			const Options& opts );
	};
}

#endif // RISE_PREMIXED_PROJECTION_H
