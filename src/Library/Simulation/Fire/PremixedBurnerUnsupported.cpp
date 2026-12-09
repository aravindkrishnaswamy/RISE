//////////////////////////////////////////////////////////////////////
//
//  PremixedBurnerUnsupported.cpp - Non-Apple stub for the Metal
//  premixed burner solver backend. Linux, Windows, and Android builds
//  compile this TU and execute on the strict IEEE CPU reference engine.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedBurnerSolver.h"

namespace RISE
{
	bool PremixedMetalBackendAvailable()
	{
		return false;
	}

	PremixedMetalSession* PremixedMetalCreate(
		const PremixedBurnerConfig&,
		const PremixedCutCellGrid&,
		const PremixedBurnerState&,
		std::string& error )
	{
		error = "Premixed Metal backend is only supported on macOS";
		return nullptr;
	}

	bool PremixedMetalStepBatch(
		PremixedMetalSession*,
		uint32_t,
		double,
		PremixedStepDiagnostics&,
		std::string& error )
	{
		error = "Premixed Metal backend is only supported on macOS";
		return false;
	}

	bool PremixedMetalDownloadState(
		PremixedMetalSession*,
		PremixedBurnerState&,
		std::string& error )
	{
		error = "Premixed Metal backend is only supported on macOS";
		return false;
	}

	bool PremixedMetalUploadState(
		PremixedMetalSession*,
		const PremixedBurnerState&,
		std::string& error )
	{
		error = "Premixed Metal backend is only supported on macOS";
		return false;
	}

	void PremixedMetalDestroy( PremixedMetalSession* )
	{
	}
}
