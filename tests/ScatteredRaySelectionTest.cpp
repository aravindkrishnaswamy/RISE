// ScatteredRaySelectionTest.cpp - Verifies ScatteredRayContainer selection
// probability laws, empirical CDF convergence, and metadata preservation across
// RGB (max-channel) and NM (spectral) modes for All / NonDiffuse / Diffuse filters.
#include <cstdio>
#include <cmath>
#include <vector>
#include <algorithm>
#include <limits>
#include "../src/Library/Interfaces/ISPF.h"

using namespace RISE;

namespace {
int checks = 0, failures = 0;

void Check( bool ok, const char* text )
{
	++checks;
	if( !ok ) { ++failures; std::printf( "FAIL %s\n", text ); }
}

ScatteredRay* SelectRay( const ScatteredRayContainer& c, int mode, double u, bool nm, double* q )
{
	return mode == 0 ? c.RandomlySelect( u, nm, q )
	     : mode == 1 ? c.RandomlySelectNonDiffuse( u, nm, q )
	                 : c.RandomlySelectDiffuse( u, nm, q );
}

bool Eligible( const ScatteredRay& r, int mode )
{
	return mode == 0 || ( mode == 1 ? ( r.type != ScatteredRay::eRayDiffuse )
	                                : ( r.type == ScatteredRay::eRayDiffuse ) );
}

double Weight( const ScatteredRay& r, bool nm )
{
	return nm ? r.krayNM : ColorMath::MaxValue( r.kray );
}

bool ProbabilityLaw( double q, double total, double weight, unsigned n )
{
	if( !std::isnormal( q ) || !std::isnormal( total ) || !std::isnormal( weight ) || !std::isnormal( q * total ) ) {
		return false;
	}
	const double roundoff = std::numeric_limits<double>::epsilon() / 2.0;
	const double gamma = ( n + 3 ) * roundoff / ( 1.0 - ( n + 3 ) * roundoff );
	return q > 0.0 && std::fabs( q * total - weight ) <= gamma * weight;
}

void RunSelectionCases()
{
	for( unsigned n = 0; n <= ScatteredRayContainer::kCapacity; ++n ) {
		for( int scenario = 0; scenario < 6; ++scenario ) {
			ScatteredRayContainer c;
			std::vector<RISEPel> savedPel;
			std::vector<double> savedNM;
			std::vector<const IORStack*> savedStack;
			for( unsigned i = 0; i < n; ++i ) {
				ScatteredRay r;
				r.type = ( scenario == 5
					? ( i == 0 ? ScatteredRay::eRayDiffuse : ScatteredRay::eRayReflection )
					: ( i % 2 ? ScatteredRay::eRayDiffuse : ScatteredRay::eRayReflection ) );
				const double w = scenario == 0 ? 0.0
				               : scenario == 1 ? NEARZERO / ( 4.0 * ( n + 1 ) )
				               : scenario == 2 ? ( i == 0 ? 0x1p-70 : 1.0 )
				               : scenario == 3 ? ( i == 0 ? 1.0 : 0.0 )
				               : double( i + 1 ) / 16.0;
				r.kray = RISEPel( w, w / 2.0, w / 4.0 );
				r.krayNM = ( scenario == 4 ? double( n - i ) / 16.0 : w );
				r.pdf = 0.125 * ( i + 1 );
				r.isDelta = ( i % 2 == 0 );
				r.ray = Ray( Point3( i, 0, 0 ), Vector3( 0, 0, 1 ) );
				r.ior_stack = new IORStack( 1.0 + i * 0.125 );
				savedPel.push_back( r.kray );
				savedNM.push_back( r.krayNM );
				savedStack.push_back( r.ior_stack );
				Check( c.AddScatteredRay( r ), "fixture admitted" );
			}
			for( int mode = 0; mode < 3; ++mode ) {
				for( bool nm : { false, true } ) {
					double total = 0.0;
					unsigned eligible = 0;
					for( unsigned i = 0; i < n; ++i ) {
						if( Eligible( c[i], mode ) ) { total += Weight( c[i], nm ); ++eligible; }
					}
					std::vector<double> variates = { 0.0, 0x1p-71, 0.25, 0.5, 0.75, std::nextafter( 1.0, 0.0 ) };
					if( total > NEARZERO ) {
						double partial = 0.0;
						for( unsigned i = 0; i < n; ++i ) {
							if( Eligible( c[i], mode ) ) {
								partial += Weight( c[i], nm );
								const double edge = partial / total;
								if( edge >= 0.0 && edge < 1.0 ) variates.push_back( edge );
								if( edge > 0.0 && edge <= 1.0 ) variates.push_back( std::nextafter( edge, 0.0 ) );
							}
						}
					}
					for( double u : variates ) {
						double q = -1.0;
						const auto* got = SelectRay( c, mode, u, nm, &q );
						Check( SelectRay( c, mode, u, nm, nullptr ) == got, "probability omitted preserves selected ray" );
						if( got ) {
							Check( Eligible( *got, mode ), "selected ray satisfies filter mode" );
						}
						const bool shortcut = got && ( mode == 0 ? n == 1 : ( n <= 2 && eligible == 1 ) );
						const double want = !got ? 0.0 : ( shortcut ? 1.0 : Weight( *got, nm ) / total );
						Check( !got || shortcut ? q == want : ProbabilityLaw( q, total, Weight( *got, nm ), n ),
							"selection probability satisfies q * total == weight" );
						if( got && !shortcut ) {
							Check( !ProbabilityLaw( q * 0.5, total, Weight( *got, nm ), n ),
								"probability oracle rejects 0.5x mutation" );
						}
						for( unsigned i = 0; i < n; ++i ) {
							Check( c[i].pdf == 0.125 * ( i + 1 ) && c[i].isDelta == ( i % 2 == 0 ) &&
								c[i].ray.origin.x == i && c[i].ray.Dir().z == 1.0 &&
								c[i].ior_stack == savedStack[i] && c[i].ior_stack->top() == 1.0 + i * 0.125 &&
								c[i].krayNM == savedNM[i] && c[i].kray.r == savedPel[i].r &&
								c[i].kray.g == savedPel[i].g && c[i].kray.b == savedPel[i].b,
								"selection preserves ray/pdf/IOR metadata" );
						}
					}
					if( total > NEARZERO ) {
						unsigned hits[ScatteredRayContainer::kCapacity] = {};
						const unsigned count = 4096;
						for( unsigned j = 0; j < count; ++j ) {
							double q = 0.0;
							auto* selected = SelectRay( c, mode, ( j + 0.5 ) / count, nm, &q );
							if( selected ) ++hits[selected - &c[0]];
						}
						for( unsigned i = 0; i < n; ++i ) {
							const double prob = Eligible( c[i], mode ) ? Weight( c[i], nm ) / total : 0.0;
							Check( std::fabs( double( hits[i] ) - prob * count ) <= 2.0,
								"empirical CDF agrees with reported distribution" );
						}
					}
				}
			}
		}
	}
}
}

int main()
{
	RunSelectionCases();
	std::printf( "ScatteredRaySelectionTest checks=%d failures=%d\n", checks, failures );
	return failures ? 1 : 0;
}
