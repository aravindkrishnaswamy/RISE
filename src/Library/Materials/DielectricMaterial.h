//////////////////////////////////////////////////////////////////////
//
//  DielectricMaterial.h - Defines a dielectric material, which is
//  is basically like glass
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: March 06, 2002
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef DIELECTRIC_MATERIAL_
#define DIELECTRIC_MATERIAL_

#include "../Interfaces/IMaterial.h"
#include "../Interfaces/IScalarPainter.h"
#include "../Interfaces/ILog.h"
#include "../Interfaces/IContinuationClosure.h"
#include "DielectricSPF.h"

namespace RISE
{
	namespace Implementation
	{
		class DielectricMaterial :
			public virtual IMaterial,
			public virtual Reference
		{
		protected:
			DielectricSPF* pSPF;

			virtual ~DielectricMaterial( )
			{
				safe_release( pSPF );
			}

		public:
			DielectricMaterial( const IScalarPainter& tau_, const IScalarPainter& ri, const IScalarPainter& scat, const bool hg,
				const Scalar* arN = 0, const Scalar* arK = 0, const Scalar* arThickness = 0, int arNLayers = 0 )
			{
				pSPF = new DielectricSPF( tau_, ri, scat, hg, arN, arK, arThickness, arNLayers );
				GlobalLog()->PrintNew( pSPF, __FILE__, __LINE__, "SPF" );
			}

			/// \return The BRDF for this material.  NULL If there is no BRDF
			inline IBSDF* GetBSDF() const {		return 0; };

			/// \return The SPF for this material.  NULL If there is no SPF
			inline ISPF* GetSPF() const {			return pSPF; };

			/// \return The emission properties for this material.  NULL If there is not an emitter
			inline IEmitter* GetEmitter() const {	return 0; };

			const IContinuationClosurePel* MakeContinuationClosurePel(
				const RayIntersectionGeometric& ri,
				const IORStack& iorStack,
				const ContinuationPathState& pathState ) const
			{
				return CreateDielectricContinuationClosurePel( *pSPF, ri, iorStack, pathState );
			}

			const IContinuationClosureNM* MakeContinuationClosureNM(
				const RayIntersectionGeometric& ri,
				const IORStack& iorStack, const Scalar nm,
				const ContinuationPathState& pathState ) const
			{
				return CreateDielectricContinuationClosureNM( *pSPF, ri, iorStack, nm, pathState );
			}

			inline bool CouldLightPassThrough() const { return true; };
			inline bool TracksInteriorContainment() const { return true; };

			SpecularInfo GetSpecularInfo(
				const RayIntersectionGeometric& ri,
				const IORStack& ior_stack
				) const
			{
				return pSPF->GetSpecularInfo( ri, ior_stack );
			}

			SpecularInfo GetSpecularInfoNM(
				const RayIntersectionGeometric& ri,
				const IORStack& ior_stack,
				const Scalar nm
				) const
			{
				return pSPF->GetSpecularInfoNM( ri, ior_stack, nm );
			}

			//! DL-09: the enclosed medium's `ior`, when it is a
			//! world-position field (see IMaterial::GetGradedIORField).
			//! Queried live, so an editor rebind of `ior` is honoured.
			const IScalarPainter* GetGradedIORField() const
			{
				const IScalarPainter& ior = pSPF->GetIOR();
				return ior.IsWorldPositionField() ? &ior : 0;
			}

			//! Read-back + rebind for the interactive editor.  All
			//! three Dielectric slots are physical-scalar pipe
			//! (IScalarPainter) per the docs/ISCALARPAINTER_REFACTOR
			//! discipline — they carry IOR / transmittance /
			//! scattering coefficients that must NOT pass through
			//! JH spectral uplift.
			inline const IScalarPainter& GetTransmittance() const { return pSPF->GetTransmittance(); }
			inline const IScalarPainter& GetIOR()           const { return pSPF->GetIOR(); }
			inline const IScalarPainter& GetScattering()    const { return pSPF->GetScattering(); }
			//! Baked construction-time scalars read-back for the snapshot
			//! clone (HG-phase flag + anodization/AR-film params; no setters).
			inline bool   GetHG()                   const { return pSPF->GetHG(); }
			inline int           GetARLayerCount()  const { return pSPF->GetARLayerCount(); }
			inline const Scalar* GetARLayerN()      const { return pSPF->GetARLayerN(); }
			inline const Scalar* GetARLayerK()      const { return pSPF->GetARLayerK(); }
			inline const Scalar* GetARLayerT()      const { return pSPF->GetARLayerT(); }
			inline void SetTransmittance( const IScalarPainter& v ) { pSPF->SetTransmittance( v ); }
			inline void SetIOR( const IScalarPainter& v )           { pSPF->SetIOR( v ); }
			inline void SetScattering( const IScalarPainter& v )    { pSPF->SetScattering( v ); }

			unsigned int GetPathDependence() const
			{
				return IMaterial::GetPathDependence() |
					pSPF->GetTransmittance().GetPathDependence() |
					pSPF->GetIOR().GetPathDependence() |
					pSPF->GetScattering().GetPathDependence();
			}
		};
	}
}

#endif

