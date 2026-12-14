//////////////////////////////////////////////////////////////////////
//
//  FireSimulationRecords.cpp - Phase-C open physical-property record subsets
//
//  Implements canonical CBOR64 record loading, exact arbitrary-precision
//  rational verification of §3.7 nullspace/stoichiometry certificates,
//  NASA-9 thermochemistry and r60 accepted-state inversion, Wilke/WMS
//  and Vreman transport laws, and C1 bicubic HITEMP gas opacity lookup.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireSimulationRecords.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>

namespace RISE
{
	namespace
	{
#include "FireSimulationRecordData.inc"
#include "FireSimulationPropaneRecordData.inc"
#include "FireSimulationWoodRecordData.inc"
#include "FireGasOpacityRecordData.inc"
// Phase 3 V2 substance records (schema_version 2); the V1 arrays above are unchanged.
#include "FireSimulationMethaneV2RecordData.inc"
#include "FireSimulationPropaneV2RecordData.inc"
#include "FireSimulationWoodV2RecordData.inc"

		const double kUniversalGasConstantJPerKMolK = 8314.46261815324;
		const char* kPentacosaneSpeciesSHA256 =
			"0cdb2a537e18c2db27994c2a8889badf32dae32cf352f973de35c68c2bff7ded";

		// ------------------------------------------------------------------
		// Exact arbitrary-precision rational arithmetic for §3.7 proofs
		// ------------------------------------------------------------------
		// Base-10^9 unsigned/signed/rational arithmetic and exact IEEE-754 binary64
		// dyadic conversion used to verify rank factorizations, projectors,
		// conditioning bounds, and stoichiometry without floating-point rounding.
		class ExactUnsigned
		{
			static const std::uint32_t kBase = 1000000000u;
			std::vector<std::uint32_t> m_words;

			void Trim()
			{
				while( !m_words.empty() && m_words.back() == 0 ) m_words.pop_back();
			}

		public:
			ExactUnsigned() {}
			explicit ExactUnsigned( const std::uint32_t value )
			{
				if( value ) m_words.push_back(value);
			}

			bool IsZero() const { return m_words.empty(); }
			bool IsOne() const { return m_words.size() == 1 && m_words[0] == 1; }
			bool IsEven() const { return IsZero() || (m_words[0]&1u) == 0; }
			std::size_t WordCount() const { return m_words.size(); }

			static bool Parse( const std::string& text, ExactUnsigned& result )
			{
				if( text.empty() || text.size() > 256 ||
					(text.size() > 1 && text[0] == '0') ) return false;
				ExactUnsigned parsed;
				for( const char digit : text ) {
					if( digit < '0' || digit > '9' ) return false;
					parsed = Multiply(parsed,ExactUnsigned(10));
					parsed = Add(parsed,ExactUnsigned(static_cast<std::uint32_t>(digit-'0')));
				}
				result = parsed;
				return true;
			}

			static int Compare( const ExactUnsigned& left, const ExactUnsigned& right )
			{
				if( left.m_words.size() != right.m_words.size() ) {
					return left.m_words.size() < right.m_words.size() ? -1 : 1;
				}
				for( std::size_t index=left.m_words.size(); index>0; --index ) {
					if( left.m_words[index-1] != right.m_words[index-1] ) {
						return left.m_words[index-1] < right.m_words[index-1] ? -1 : 1;
					}
				}
				return 0;
			}

			static ExactUnsigned Add( const ExactUnsigned& left, const ExactUnsigned& right )
			{
				ExactUnsigned result;
				const std::size_t count = std::max(left.m_words.size(),right.m_words.size());
				result.m_words.resize(count,0);
				std::uint64_t carry = 0;
				for( std::size_t index=0; index<count; ++index ) {
					const std::uint64_t value = carry+
						(index < left.m_words.size() ? left.m_words[index] : 0)+
						(index < right.m_words.size() ? right.m_words[index] : 0);
					result.m_words[index] = static_cast<std::uint32_t>(value%kBase);
					carry = value/kBase;
				}
				if( carry ) result.m_words.push_back(static_cast<std::uint32_t>(carry));
				return result;
			}

			static ExactUnsigned Subtract( const ExactUnsigned& left, const ExactUnsigned& right )
			{
				ExactUnsigned result;
				result.m_words.resize(left.m_words.size(),0);
				std::int64_t borrow = 0;
				for( std::size_t index=0; index<left.m_words.size(); ++index ) {
					std::int64_t value = static_cast<std::int64_t>(left.m_words[index])-borrow-
						(index < right.m_words.size() ? right.m_words[index] : 0);
					if( value < 0 ) { value += kBase; borrow = 1; } else borrow = 0;
					result.m_words[index] = static_cast<std::uint32_t>(value);
				}
				result.Trim();
				return result;
			}

			static ExactUnsigned Multiply( const ExactUnsigned& left, const ExactUnsigned& right )
			{
				ExactUnsigned result;
				if( left.IsZero() || right.IsZero() ) return result;
				result.m_words.assign(left.m_words.size()+right.m_words.size(),0);
				for( std::size_t i=0; i<left.m_words.size(); ++i ) {
					std::uint64_t carry = 0;
					for( std::size_t j=0; j<right.m_words.size(); ++j ) {
						const std::uint64_t value = result.m_words[i+j]+carry+
							static_cast<std::uint64_t>(left.m_words[i])*right.m_words[j];
						result.m_words[i+j] = static_cast<std::uint32_t>(value%kBase);
						carry = value/kBase;
					}
					std::size_t index = i+right.m_words.size();
					while( carry ) {
						const std::uint64_t value = result.m_words[index]+carry;
						result.m_words[index] = static_cast<std::uint32_t>(value%kBase);
						carry = value/kBase;
						++index;
					}
				}
				result.Trim();
				return result;
			}

			void DivideByTwo()
			{
				std::uint64_t carry = 0;
				for( std::size_t index=m_words.size(); index>0; --index ) {
					const std::uint64_t value = carry*kBase+m_words[index-1];
					m_words[index-1] = static_cast<std::uint32_t>(value/2);
					carry = value%2;
				}
				Trim();
			}

			void MultiplyByTwo()
			{
				*this = Multiply(*this,ExactUnsigned(2));
			}

			long double ToLongDouble() const
			{
				long double result = 0.0L;
				for( std::size_t index=m_words.size(); index>0; --index ) {
					result = result*static_cast<long double>(kBase)+m_words[index-1];
				}
				return result;
			}
		};

		struct ExactSigned
		{
			bool negative;
			ExactUnsigned magnitude;

			ExactSigned() : negative(false) {}
			explicit ExactSigned( const ExactUnsigned& value, const bool isNegative=false ) :
				negative(isNegative && !value.IsZero()), magnitude(value) {}

			static ExactSigned Add( const ExactSigned& left, const ExactSigned& right )
			{
				if( left.negative == right.negative ) {
					return ExactSigned(ExactUnsigned::Add(left.magnitude,right.magnitude),left.negative);
				}
				const int comparison = ExactUnsigned::Compare(left.magnitude,right.magnitude);
				if( comparison == 0 ) return ExactSigned();
				return comparison > 0 ?
					ExactSigned(ExactUnsigned::Subtract(left.magnitude,right.magnitude),left.negative) :
					ExactSigned(ExactUnsigned::Subtract(right.magnitude,left.magnitude),right.negative);
			}

			static ExactSigned Multiply( const ExactSigned& left, const ExactSigned& right )
			{
				return ExactSigned(ExactUnsigned::Multiply(left.magnitude,right.magnitude),
					left.negative != right.negative);
			}
		};

		struct ExactRational
		{
			ExactSigned numerator;
			ExactUnsigned denominator;

			ExactRational() : denominator(1) {}
			bool IsZero() const { return numerator.magnitude.IsZero(); }

			static ExactRational Add( const ExactRational& left, const ExactRational& right )
			{
				ExactRational result;
				const ExactSigned leftScaled(ExactUnsigned::Multiply(
					left.numerator.magnitude,right.denominator),left.numerator.negative);
				const ExactSigned rightScaled(ExactUnsigned::Multiply(
					right.numerator.magnitude,left.denominator),right.numerator.negative);
				result.numerator = ExactSigned::Add(leftScaled,rightScaled);
				result.denominator = ExactUnsigned::Multiply(left.denominator,right.denominator);
				return result;
			}

			static ExactRational Multiply( const ExactRational& left, const ExactRational& right )
			{
				ExactRational result;
				result.numerator = ExactSigned::Multiply(left.numerator,right.numerator);
				result.denominator = ExactUnsigned::Multiply(left.denominator,right.denominator);
				return result;
			}

			static ExactRational Divide( const ExactRational& numerator,
				const ExactRational& divisor )
			{
				ExactRational result;
				result.numerator = ExactSigned(ExactUnsigned::Multiply(
					numerator.numerator.magnitude,divisor.denominator),
					numerator.numerator.negative != divisor.numerator.negative);
				result.denominator = ExactUnsigned::Multiply(
					numerator.denominator,divisor.numerator.magnitude);
				return result;
			}

			static bool Equal( const ExactRational& left, const ExactRational& right )
			{
				const ExactSigned lhs(ExactUnsigned::Multiply(
					left.numerator.magnitude,right.denominator),left.numerator.negative);
				const ExactSigned rhs(ExactUnsigned::Multiply(
					right.numerator.magnitude,left.denominator),right.numerator.negative);
				return lhs.negative == rhs.negative &&
					ExactUnsigned::Compare(lhs.magnitude,rhs.magnitude) == 0;
			}

			long double ToLongDouble() const
			{
				const long double value = numerator.magnitude.ToLongDouble()/denominator.ToLongDouble();
				return numerator.negative ? -value : value;
			}
		};

		ExactUnsigned ExactUnsignedFromBinary( const std::uint64_t value )
		{
			ExactUnsigned result;
			for( int bit=63; bit>=0; --bit ) {
				result.MultiplyByTwo();
				if( value&(std::uint64_t(1)<<bit) ) {
					result = ExactUnsigned::Add(result,ExactUnsigned(1));
				}
			}
			return result;
		}

		ExactRational ExactBinary64( const double value )
		{
			ExactRational result;
			std::uint64_t bits = 0;
			std::memcpy(&bits,&value,sizeof(bits));
			const bool negative = (bits>>63) != 0;
			const std::uint64_t exponentBits = (bits>>52)&0x7ffu;
			const std::uint64_t fractionBits = bits&((std::uint64_t(1)<<52)-1);
			if( exponentBits == 0 && fractionBits == 0 ) return result;
			const std::uint64_t significand = exponentBits == 0 ? fractionBits :
				(std::uint64_t(1)<<52)|fractionBits;
			const int exponent = exponentBits == 0 ? -1074 :
				static_cast<int>(exponentBits)-1023-52;
			result.numerator = ExactSigned(ExactUnsignedFromBinary(significand),negative);
			if( exponent >= 0 ) {
				for( int shift=0; shift<exponent; ++shift ) result.numerator.magnitude.MultiplyByTwo();
			} else {
				for( int shift=0; shift<-exponent; ++shift ) result.denominator.MultiplyByTwo();
			}
			return result;
		}

		ExactRational ExactAbsolute( ExactRational value )
		{
			value.numerator.negative = false;
			return value;
		}


		bool ExactNonnegativeLessOrEqual(
			const ExactRational& left,
			const ExactRational& right
			)
		{
			if( left.numerator.negative || right.numerator.negative ) return false;
			return ExactUnsigned::Compare(
				ExactUnsigned::Multiply(left.numerator.magnitude,right.denominator),
				ExactUnsigned::Multiply(right.numerator.magnitude,left.denominator)) <= 0;
		}

		ExactRational ExactMaximum(
			const ExactRational& left,
			const ExactRational& right
			)
		{
			return ExactNonnegativeLessOrEqual(left,right) ? right : left;
		}

		// The binary64 nearest an exact rational (ties to even), found by comparing
		// the exact errors of the long-double estimate and its two neighbours.  The
		// estimate (one rounded division of rounded word sums) is within one ulp.
		double ExactRationalToNearestBinary64( const ExactRational& value )
		{
			const double estimate = static_cast<double>(value.ToLongDouble());
			if( !std::isfinite(estimate) ) return estimate;
			auto errorOf = [&value]( const double candidate ) {
				ExactRational negated = ExactBinary64(candidate);
				negated.numerator.negative = !negated.IsZero() && !negated.numerator.negative;
				return ExactAbsolute(ExactRational::Add(value,negated));
			};
			double best = estimate;
			ExactRational bestError = errorOf(estimate);
			const double neighbours[2] = {
				std::nextafter(estimate,-std::numeric_limits<double>::infinity()),
				std::nextafter(estimate,std::numeric_limits<double>::infinity())
			};
			for( const double candidate : neighbours ) {
				const ExactRational candidateError = errorOf(candidate);
				if( ExactRational::Equal(candidateError,bestError) ) {
					std::uint64_t bits = 0;
					std::memcpy(&bits,&candidate,sizeof(bits));
					if( (bits&1u) == 0u ) best = candidate;
				} else if( ExactNonnegativeLessOrEqual(candidateError,bestError) ) {
					best = candidate; bestError = candidateError;
				}
			}
			return best;
		}

		bool Fail( std::string* error, const std::string& message )
		{
			if( error ) *error = message;
			return false;
		}

		bool GreatestCommonDivisor(
			ExactUnsigned left,
			ExactUnsigned right,
			ExactUnsigned& result
			)
		{
			if( left.IsZero() ) { result = right; return true; }
			if( right.IsZero() ) { result = left; return true; }
			std::size_t commonTwos = 0, work = 0;
			while( left.IsEven() && right.IsEven() ) {
				left.DivideByTwo(); right.DivideByTwo(); ++commonTwos;
				if( ++work > 100000 ) return false;
			}
			while( left.IsEven() ) {
				left.DivideByTwo();
				if( ++work > 100000 ) return false;
			}
			while( !right.IsZero() ) {
				while( right.IsEven() ) {
					right.DivideByTwo();
					if( ++work > 100000 ) return false;
				}
				if( ExactUnsigned::Compare(left,right) > 0 ) std::swap(left,right);
				right = ExactUnsigned::Subtract(right,left);
				if( ++work > 100000 ) return false;
			}
			for( std::size_t index=0; index<commonTwos; ++index ) left.MultiplyByTwo();
			result = left;
			return true;
		}

		const RISECBOR64::Value* Required(
			const RISECBOR64::Value& map,
			const char* key,
			const RISECBOR64::Value::Type type,
			std::string* error
			)
		{
			if( map.GetType() != RISECBOR64::Value::Map ) {
				Fail(error,"fire-simulation semantic value is not a map");
				return 0;
			}
			const RISECBOR64::Value* value = map.Find(key);
			if( !value || value->GetType() != type ) {
				Fail(error,std::string("fire-simulation field '")+key+"' is missing or has the wrong type");
				return 0;
			}
			return value;
		}

		bool ReadText(
			const RISECBOR64::Value& map, const char* key,
			std::string& result, std::string* error );
		bool ReadFloat(
			const RISECBOR64::Value& map, const char* key,
			double& result, std::string* error );
		bool ReadFloatArray(
			const RISECBOR64::Value& value, std::vector<double>& result,
			std::string* error );

		bool ReadExactRational(
			const RISECBOR64::Value& encoded,
			ExactRational& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* numerator = Required(
				encoded,"numerator",RISECBOR64::Value::Text,error);
			const RISECBOR64::Value* denominator = Required(
				encoded,"denominator",RISECBOR64::Value::Text,error);
			if( !numerator || !denominator || encoded.GetMap().size() != 2 ) {
				return Fail(error,"fire-simulation exact rational is malformed");
			}
			const std::string numeratorText = numerator->GetText();
			const bool negative = !numeratorText.empty() && numeratorText[0] == '-';
			const std::string magnitudeText = negative ? numeratorText.substr(1) : numeratorText;
			ExactUnsigned magnitude, divisor;
			if( magnitudeText.empty() || (negative && magnitudeText == "0") ||
				!ExactUnsigned::Parse(magnitudeText,magnitude) ||
				!ExactUnsigned::Parse(denominator->GetText(),result.denominator) ||
				result.denominator.IsZero() ||
				!GreatestCommonDivisor(magnitude,result.denominator,divisor) ||
				!divisor.IsOne() ) {
				return Fail(error,"fire-simulation exact rational is not canonical and reduced");
			}
			result.numerator = ExactSigned(magnitude,negative);
			return true;
		}

		struct ExactMatrix
		{
			std::size_t rows;
			std::size_t columns;
			std::vector<ExactRational> entries;

			ExactMatrix() : rows(0), columns(0) {}
			const ExactRational& At( const std::size_t row, const std::size_t column ) const
			{
				return entries[row*columns+column];
			}
		};

		bool ReadExactMatrix(
			const RISECBOR64::Value& encoded,
			ExactMatrix& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* rows = Required(
				encoded,"rows",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* columns = Required(
				encoded,"columns",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* entries = Required(
				encoded,"entries",RISECBOR64::Value::Array,error);
			if( !rows || !columns || !entries || encoded.GetMap().size() != 3 ||
				rows->GetIntegerArgument() == 0 || rows->GetIntegerArgument() > 16 ||
				columns->GetIntegerArgument() == 0 || columns->GetIntegerArgument() > 16 ||
				entries->GetArray().size() != rows->GetIntegerArgument() ) {
				return Fail(error,"fire-simulation exact matrix dimensions are malformed");
			}
			result = ExactMatrix();
			result.rows = static_cast<std::size_t>(rows->GetIntegerArgument());
			result.columns = static_cast<std::size_t>(columns->GetIntegerArgument());
			result.entries.reserve(result.rows*result.columns);
			for( const RISECBOR64::Value& row : entries->GetArray() ) {
				if( row.GetType() != RISECBOR64::Value::Array ||
					row.GetArray().size() != result.columns ) {
					return Fail(error,"fire-simulation exact matrix row is malformed");
				}
				for( const RISECBOR64::Value& value : row.GetArray() ) {
					ExactRational rational;
					if( !ReadExactRational(value,rational,error) ) return false;
					result.entries.push_back(rational);
				}
			}
			return true;
		}

		bool ExactMatrixEqual( const ExactMatrix& left, const ExactMatrix& right )
		{
			if( left.rows != right.rows || left.columns != right.columns ) return false;
			for( std::size_t index=0; index<left.entries.size(); ++index ) {
				if( !ExactRational::Equal(left.entries[index],right.entries[index]) ) return false;
			}
			return true;
		}

		bool ExactMatrixMultiply(
			const ExactMatrix& left,
			const ExactMatrix& right,
			ExactMatrix& result
			)
		{
			if( left.columns != right.rows ) return false;
			result = ExactMatrix();
			result.rows = left.rows;
			result.columns = right.columns;
			result.entries.assign(result.rows*result.columns,ExactRational());
			for( std::size_t row=0; row<result.rows; ++row ) {
				for( std::size_t column=0; column<result.columns; ++column ) {
					ExactRational sum;
					for( std::size_t inner=0; inner<left.columns; ++inner ) {
						sum = ExactRational::Add(sum,ExactRational::Multiply(
							left.At(row,inner),right.At(inner,column)));
					}
					result.entries[row*result.columns+column] = sum;
				}
			}
			return true;
		}

		ExactRational ExactDeterminantRecursive(
			const ExactMatrix& matrix,
			std::vector<bool>& used,
			const std::size_t row,
			bool& valid
			)
		{
			if( row == matrix.rows ) {
				ExactRational one;
				one.numerator = ExactSigned(ExactUnsigned(1));
				return one;
			}
			ExactRational sum;
			for( std::size_t column=0; column<matrix.columns; ++column ) {
				if( used[column] ) continue;
				std::size_t usedAfter = 0;
				for( std::size_t prior=column+1; prior<used.size(); ++prior ) {
					if( used[prior] ) ++usedAfter;
				}
				used[column] = true;
				ExactRational term = ExactRational::Multiply(matrix.At(row,column),
					ExactDeterminantRecursive(matrix,used,row+1,valid));
				used[column] = false;
				if( usedAfter&1u ) term.numerator.negative =
					!term.numerator.magnitude.IsZero() && !term.numerator.negative;
				sum = ExactRational::Add(sum,term);
			}
			return sum;
		}

		bool ExactDeterminant( const ExactMatrix& matrix, ExactRational& result )
		{
			if( matrix.rows == 0 || matrix.rows != matrix.columns || matrix.rows > 8 ) return false;
			std::vector<bool> used(matrix.columns,false);
			bool valid = true;
			result = ExactDeterminantRecursive(matrix,used,0,valid);
			return valid;
		}

		bool ReadIndexArray(
			const RISECBOR64::Value& owner,
			const char* key,
			std::vector<std::size_t>& result,
			const std::size_t limit,
			std::string* error
			)
		{
			const RISECBOR64::Value* encoded = Required(
				owner,key,RISECBOR64::Value::Array,error);
			if( !encoded || encoded->GetArray().empty() || encoded->GetArray().size() > limit ) return false;
			result.clear();
			std::set<std::size_t> unique;
			for( const RISECBOR64::Value& value : encoded->GetArray() ) {
				if( value.GetType() != RISECBOR64::Value::UnsignedInteger ||
					value.GetIntegerArgument() >= limit ) {
					return Fail(error,"fire-simulation pivot index is outside its matrix");
				}
				const std::size_t index = static_cast<std::size_t>(value.GetIntegerArgument());
				if( !unique.insert(index).second ) return Fail(error,"fire-simulation pivot index is duplicated");
				result.push_back(index);
			}
			return true;
		}

		ExactMatrix ExactMinor(
			const ExactMatrix& source,
			const std::vector<std::size_t>& rows,
			const std::vector<std::size_t>& columns
			)
		{
			ExactMatrix result;
			result.rows = rows.size(); result.columns = columns.size();
			for( const std::size_t row : rows ) {
				for( const std::size_t column : columns ) result.entries.push_back(source.At(row,column));
			}
			return result;
		}

		bool ReadTextArray(
			const RISECBOR64::Value& owner,
			const char* key,
			std::vector<std::string>& result,
			const std::size_t maximum,
			std::string* error
			)
		{
			const RISECBOR64::Value* encoded = Required(
				owner,key,RISECBOR64::Value::Array,error);
			if( !encoded || encoded->GetArray().empty() || encoded->GetArray().size() > maximum ) return false;
			result.clear();
			std::set<std::string> unique;
			for( const RISECBOR64::Value& value : encoded->GetArray() ) {
				if( value.GetType() != RISECBOR64::Value::Text || value.GetText().empty() ||
					!unique.insert(value.GetText()).second ) {
					return Fail(error,"fire-simulation ordered text array is malformed");
				}
				result.push_back(value.GetText());
			}
			return true;
		}

		bool ExactMatrixIsZero( const ExactMatrix& matrix )
		{
			for( const ExactRational& value : matrix.entries ) if( !value.IsZero() ) return false;
			return true;
		}

		bool ReadFloatMatrix(
			const RISECBOR64::Value& encoded,
			std::vector<double>& result,
			std::size_t& rows,
			std::size_t& columns,
			std::string* error
			)
		{
			const RISECBOR64::Value* encodedRows = Required(
				encoded,"rows",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* encodedColumns = Required(
				encoded,"columns",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* entries = Required(
				encoded,"entries",RISECBOR64::Value::Array,error);
			std::string layout, digest;
			if( !encodedRows || !encodedColumns || !entries || encoded.GetMap().size() != 5 ||
				!ReadText(encoded,"binary64_layout",layout,error) ||
				layout != "ieee754_big_endian_row_major" ||
				!ReadText(encoded,"binary64_sha256",digest,error) || digest.size() != 64 ||
				encodedRows->GetIntegerArgument() == 0 || encodedRows->GetIntegerArgument() > 16 ||
				encodedColumns->GetIntegerArgument() == 0 || encodedColumns->GetIntegerArgument() > 16 ||
				entries->GetArray().size() != encodedRows->GetIntegerArgument() ) {
				return Fail(error,"fire-simulation binary64 matrix is malformed");
			}
			rows = static_cast<std::size_t>(encodedRows->GetIntegerArgument());
			columns = static_cast<std::size_t>(encodedColumns->GetIntegerArgument());
			result.clear(); result.reserve(rows*columns);
			RISECBOR64::Bytes packed;
			packed.reserve(rows*columns*8);
			for( const RISECBOR64::Value& row : entries->GetArray() ) {
				std::vector<double> values;
				if( !ReadFloatArray(row,values,error) || values.size() != columns ) return false;
				for( const double value : values ) {
					std::uint64_t bits = 0;
					std::memcpy(&bits,&value,sizeof(bits));
					for( int shift=56; shift>=0; shift-=8 ) {
						packed.push_back(static_cast<unsigned char>((bits>>shift)&0xffu));
					}
					result.push_back(value);
				}
			}
			return RISECBOR64::SHA256Hex(packed) == digest ||
				Fail(error,"fire-simulation binary64 matrix digest mismatch");
		}

		// ------------------------------------------------------------------
		// §3.7 nullspace certificate verifier (exact rational + fp64 envelopes)
		// ------------------------------------------------------------------
		// Replays exact rank factorization (L*R = A, nonzero pivot minor),
		// nullspace basis (A*B = 0, full-rank minor), symmetric idempotent exact
		// projector, outward Gram-determinant sigma_min bound, and exact-dyadic
		// fp64 residual envelopes (128, 128, 1024 eps64) on the orthonormal basis.
		bool ValidateNullspaceCertificate(
			const RISECBOR64::Value& encoded,
			const char* expectedKind,
			const std::vector<std::string>& expectedRows,
			const std::vector<std::string>& expectedState,
			FireCertifiedNullspace& result,
			std::string* error
			)
		{
			std::string kind;
			std::vector<std::string> rowOrder, stateOrder;
			const RISECBOR64::Value* rankValue = Required(
				encoded,"declared_rank",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* constraintValue = Required(
				encoded,"constraint_matrix",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* factorization = Required(
				encoded,"rank_factorization",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* nullspace = Required(
				encoded,"exact_nullspace",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* projectorValue = Required(
				encoded,"exact_projector",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* conditioning = Required(
				encoded,"conditioning_certificate",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* numericalValue = Required(
				encoded,"orthonormal_nullspace",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* envelopes = Required(
				encoded,"residual_envelopes",RISECBOR64::Value::Map,error);
			if( !rankValue || !constraintValue || !factorization || !nullspace ||
				!projectorValue || !conditioning || !numericalValue || !envelopes ||
				encoded.GetMap().size() != 11 ||
				!ReadText(encoded,"record_kind",kind,error) || kind != expectedKind ||
				!ReadTextArray(encoded,"constraint_row_order",rowOrder,16,error) ||
				!ReadTextArray(encoded,"state_order",stateOrder,16,error) ||
				rowOrder != expectedRows || stateOrder != expectedState ) {
				return Fail(error,"fire-simulation nullspace certificate header is malformed");
			}
			const std::size_t rank = static_cast<std::size_t>(rankValue->GetIntegerArgument());
			if( rank == 0 || rank > rowOrder.size() || rank >= stateOrder.size() ) {
				return Fail(error,"fire-simulation nullspace rank is invalid");
			}

			ExactMatrix constraint, left, right, product, exactBasis, nullResidual, projector;
			const RISECBOR64::Value* leftValue = Required(
				*factorization,"left",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* rightValue = Required(
				*factorization,"right",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* factorDetValue = Required(
				*factorization,"pivot_minor_determinant",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* basisValue = Required(
				*nullspace,"basis",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* nullDetValue = Required(
				*nullspace,"pivot_minor_determinant",RISECBOR64::Value::Map,error);
			std::vector<std::size_t> factorRows, factorColumns, nullRows, nullColumns;
			ExactRational factorDet, nullDet, verifiedDet;
			if( !leftValue || !rightValue || !factorDetValue || !basisValue || !nullDetValue ||
				factorization->GetMap().size() != 5 || nullspace->GetMap().size() != 4 ||
				!ReadExactMatrix(*constraintValue,constraint,error) ||
				constraint.rows != rowOrder.size() || constraint.columns != stateOrder.size() ||
				!ReadExactMatrix(*leftValue,left,error) || left.rows != constraint.rows || left.columns != rank ||
				!ReadExactMatrix(*rightValue,right,error) || right.rows != rank || right.columns != constraint.columns ||
				!ExactMatrixMultiply(left,right,product) || !ExactMatrixEqual(product,constraint) ||
				!ReadIndexArray(*factorization,"pivot_rows",factorRows,constraint.rows,error) ||
				!ReadIndexArray(*factorization,"pivot_columns",factorColumns,constraint.columns,error) ||
				factorRows.size() != rank || factorColumns.size() != rank ||
				!ReadExactRational(*factorDetValue,factorDet,error) || factorDet.IsZero() ||
				!ExactDeterminant(ExactMinor(constraint,factorRows,factorColumns),verifiedDet) ||
				!ExactRational::Equal(factorDet,verifiedDet) ||
				!ReadExactMatrix(*basisValue,exactBasis,error) || exactBasis.rows != constraint.columns ||
				exactBasis.columns != constraint.columns-rank ||
				!ExactMatrixMultiply(constraint,exactBasis,nullResidual) || !ExactMatrixIsZero(nullResidual) ||
				!ReadIndexArray(*nullspace,"pivot_rows",nullRows,exactBasis.rows,error) ||
				!ReadIndexArray(*nullspace,"pivot_columns",nullColumns,exactBasis.columns,error) ||
				nullRows.size() != exactBasis.columns || nullColumns.size() != exactBasis.columns ||
				!ReadExactRational(*nullDetValue,nullDet,error) || nullDet.IsZero() ||
				!ExactDeterminant(ExactMinor(exactBasis,nullRows,nullColumns),verifiedDet) ||
				!ExactRational::Equal(nullDet,verifiedDet) ||
				!ReadExactMatrix(*projectorValue,projector,error) ||
				projector.rows != constraint.columns || projector.columns != constraint.columns ) {
				return Fail(error,"fire-simulation exact nullspace certificate is false");
			}

			for( std::size_t row=0; row<projector.rows; ++row ) {
				for( std::size_t column=0; column<projector.columns; ++column ) {
					if( !ExactRational::Equal(projector.At(row,column),projector.At(column,row)) ) {
						return Fail(error,"fire-simulation exact projector is not symmetric");
					}
				}
			}
			ExactMatrix projectorSquared, projectedBasis;
			if( !ExactMatrixMultiply(projector,projector,projectorSquared) ||
				!ExactMatrixEqual(projectorSquared,projector) ||
				!ExactMatrixMultiply(projector,exactBasis,projectedBasis) ||
				!ExactMatrixEqual(projectedBasis,exactBasis) ) {
				return Fail(error,"fire-simulation exact projector does not span the certified nullspace");
			}

			// r56 conditioning proof.  The generator rounds the lower endpoint
			// downward, while this loader replays the bound in exact rationals:
			// sigma_min^2 >= det(A A^T)/||A||_F^(2(m-1)).
			std::string conditioningMethod, conditioningRounding;
			double conditioningLower = 0.0;
			ExactRational encodedLower, encodedGramDet, encodedFrobenius;
			const RISECBOR64::Value* lowerExact = Required(
				*conditioning,"lower_bound_exact_dyadic",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* gramDetValue = Required(
				*conditioning,"gram_determinant",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* frobeniusValue = Required(
				*conditioning,"frobenius_norm_squared",RISECBOR64::Value::Map,error);
			if( !lowerExact || !gramDetValue || !frobeniusValue ||
				conditioning->GetMap().size() != 6 ||
				!ReadText(*conditioning,"method",conditioningMethod,error) ||
				conditioningMethod != "gram_determinant_frobenius_outward_interval_v1" ||
				!ReadText(*conditioning,"outward_rounding",conditioningRounding,error) ||
				conditioningRounding != "binary64_lower_endpoint_toward_negative_infinity" ||
				!ReadFloat(*conditioning,"smallest_singular_value_lower_bound",
					conditioningLower,error) || conditioningLower <= 0.0 ||
				!ReadExactRational(*lowerExact,encodedLower,error) ||
				!ReadExactRational(*gramDetValue,encodedGramDet,error) || encodedGramDet.IsZero() ||
				!ReadExactRational(*frobeniusValue,encodedFrobenius,error) ||
				encodedFrobenius.IsZero() ||
				!ExactRational::Equal(encodedLower,ExactBinary64(conditioningLower)) ) {
				return Fail(error,"fire-simulation conditioning certificate is malformed");
			}
			ExactMatrix gram;
			gram.rows = constraint.rows; gram.columns = constraint.rows;
			gram.entries.assign(gram.rows*gram.columns,ExactRational());
			ExactRational computedFrobenius;
			for( std::size_t row=0; row<constraint.rows; ++row ) {
				for( std::size_t column=0; column<constraint.columns; ++column ) {
					computedFrobenius = ExactRational::Add(computedFrobenius,
						ExactRational::Multiply(constraint.At(row,column),constraint.At(row,column)));
				}
				for( std::size_t other=0; other<constraint.rows; ++other ) {
					ExactRational sum;
					for( std::size_t column=0; column<constraint.columns; ++column ) {
						sum = ExactRational::Add(sum,ExactRational::Multiply(
							constraint.At(row,column),constraint.At(other,column)));
					}
					gram.entries[row*gram.columns+other] = sum;
				}
			}
			ExactRational computedGramDet;
			if( !ExactDeterminant(gram,computedGramDet) || computedGramDet.IsZero() ||
				computedGramDet.numerator.negative ||
				!ExactRational::Equal(computedGramDet,encodedGramDet) ||
				!ExactRational::Equal(computedFrobenius,encodedFrobenius) ) {
				return Fail(error,"fire-simulation conditioning exact invariants are false");
			}
			ExactRational conditioningLeft = ExactRational::Multiply(encodedLower,encodedLower);
			for( std::size_t exponent=1; exponent<constraint.rows; ++exponent ) {
				conditioningLeft = ExactRational::Multiply(conditioningLeft,computedFrobenius);
			}
			if( !ExactNonnegativeLessOrEqual(conditioningLeft,computedGramDet) ) {
				return Fail(error,"fire-simulation sigma-min lower bound is not outward conservative");
			}

			std::vector<double> numerical;
			std::size_t numericalRows = 0, numericalColumns = 0;
			double factorAN = 0.0, factorOrthogonal = 0.0, factorProjector = 0.0;
			double measuredAN = 0.0, measuredOrthogonal = 0.0, measuredProjector = 0.0;
			if( !ReadFloatMatrix(*numericalValue,numerical,numericalRows,numericalColumns,error) ) {
				return false;
			}
			if( numericalRows != constraint.columns || numericalColumns != constraint.columns-rank ||
				!ReadFloat(*envelopes,"A_N_infinity_factor_epsilon64",factorAN,error) || factorAN != 128.0 ||
				!ReadFloat(*envelopes,"Nt_N_minus_I_infinity_factor_epsilon64",factorOrthogonal,error) ||
					factorOrthogonal != 128.0 ||
				!ReadFloat(*envelopes,"NNt_minus_exact_projector_infinity_factor_epsilon64",factorProjector,error) ||
					factorProjector != 1024.0 ||
				!ReadFloat(*envelopes,"generator_measured_A_N_infinity",measuredAN,error) || measuredAN < 0.0 ||
				!ReadFloat(*envelopes,"generator_measured_Nt_N_minus_I_infinity",measuredOrthogonal,error) ||
					measuredOrthogonal < 0.0 ||
				!ReadFloat(*envelopes,"generator_measured_projector_infinity",measuredProjector,error) ||
					measuredProjector < 0.0 ) {
				return Fail(error,"fire-simulation numerical nullspace envelope is malformed");
			}

			// §3.7 treats every canonical binary64 entry as its exact dyadic
			// rational.  Accumulating the three acceptance expressions in that
			// field is stronger than a directed-rounding implementation: each
			// result is a zero-width interval containing the mathematical value,
			// independent of the platform's long-double format.
			ExactRational matrixNorm, residualNorm;
			for( std::size_t row=0; row<constraint.rows; ++row ) {
				ExactRational rowNorm, residualRow;
				for( std::size_t column=0; column<constraint.columns; ++column ) {
					rowNorm = ExactRational::Add(rowNorm,
						ExactAbsolute(constraint.At(row,column)));
				}
				for( std::size_t basisColumn=0; basisColumn<numericalColumns; ++basisColumn ) {
					ExactRational value;
					for( std::size_t column=0; column<constraint.columns; ++column ) {
						value = ExactRational::Add(value,ExactRational::Multiply(
							constraint.At(row,column),ExactBinary64(
								numerical[column*numericalColumns+basisColumn])));
					}
					residualRow = ExactRational::Add(residualRow,ExactAbsolute(value));
				}
				matrixNorm = ExactMaximum(matrixNorm,rowNorm);
				residualNorm = ExactMaximum(residualNorm,residualRow);
			}
			ExactRational orthogonalNorm;
			for( std::size_t row=0; row<numericalColumns; ++row ) {
				ExactRational rowNorm;
				for( std::size_t column=0; column<numericalColumns; ++column ) {
					ExactRational value = ExactBinary64(row == column ? -1.0 : 0.0);
					for( std::size_t inner=0; inner<numericalRows; ++inner ) {
						value = ExactRational::Add(value,ExactRational::Multiply(
							ExactBinary64(numerical[inner*numericalColumns+row]),
							ExactBinary64(numerical[inner*numericalColumns+column])));
					}
					rowNorm = ExactRational::Add(rowNorm,ExactAbsolute(value));
				}
				orthogonalNorm = ExactMaximum(orthogonalNorm,rowNorm);
			}
			ExactRational projectorNorm;
			for( std::size_t row=0; row<numericalRows; ++row ) {
				ExactRational rowNorm;
				for( std::size_t column=0; column<numericalRows; ++column ) {
					ExactRational value = projector.At(row,column);
					value.numerator.negative = !value.IsZero() && !value.numerator.negative;
					for( std::size_t inner=0; inner<numericalColumns; ++inner ) {
						value = ExactRational::Add(value,ExactRational::Multiply(
							ExactBinary64(numerical[row*numericalColumns+inner]),
							ExactBinary64(numerical[column*numericalColumns+inner])));
					}
					rowNorm = ExactRational::Add(rowNorm,ExactAbsolute(value));
				}
				projectorNorm = ExactMaximum(projectorNorm,rowNorm);
			}
			const ExactRational one = ExactBinary64(1.0);
			const ExactRational epsilon = ExactBinary64(std::numeric_limits<double>::epsilon());
			const ExactRational residualLimit = ExactRational::Multiply(
				ExactRational::Multiply(ExactBinary64(factorAN),epsilon),
				ExactMaximum(one,matrixNorm));
			const ExactRational orthogonalLimit = ExactRational::Multiply(
				ExactBinary64(factorOrthogonal),epsilon);
			const ExactRational projectorLimit = ExactRational::Multiply(
				ExactBinary64(factorProjector),epsilon);
			if( !ExactNonnegativeLessOrEqual(residualNorm,residualLimit) ||
				!ExactNonnegativeLessOrEqual(orthogonalNorm,orthogonalLimit) ||
				!ExactNonnegativeLessOrEqual(projectorNorm,projectorLimit) ) {
				return Fail(error,"fire-simulation numerical nullspace certificate exceeds its fp64 envelope");
			}

			result = FireCertifiedNullspace();
			result.stateOrder = stateOrder;
			result.constraintRowOrder = rowOrder;
			result.constraintRows = constraint.rows;
			result.stateDimension = constraint.columns;
			result.declaredRank = rank;
			result.nullity = numericalColumns;
			result.orthonormalBasis = numerical;
			result.constraintMatrix.reserve(constraint.entries.size());
			for( const ExactRational& value : constraint.entries ) {
				result.constraintMatrix.push_back(static_cast<double>(value.ToLongDouble()));
			}
			return true;
		}

		bool ReadRationalArray(
			const RISECBOR64::Value& owner,
			const char* key,
			std::vector<ExactRational>& exact,
			std::vector<double>& numeric,
			const std::size_t expected,
			std::string* error
			)
		{
			const RISECBOR64::Value* encoded = Required(
				owner,key,RISECBOR64::Value::Array,error);
			if( !encoded || encoded->GetArray().size() != expected ) {
				return Fail(error,"fire-simulation rational vector has the wrong dimension");
			}
			exact.clear(); numeric.clear();
			for( const RISECBOR64::Value& value : encoded->GetArray() ) {
				ExactRational rational;
				if( !ReadExactRational(value,rational,error) ) return false;
				exact.push_back(rational);
				numeric.push_back(static_cast<double>(rational.ToLongDouble()));
			}
			return true;
		}

		// ------------------------------------------------------------------
		// CBOR readers, provenance/uncertainty, and thermochemistry certificates
		// ------------------------------------------------------------------
		bool ReadText(
			const RISECBOR64::Value& map,
			const char* key,
			std::string& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* value = Required(
				map,key,RISECBOR64::Value::Text,error);
			if( !value ) return false;
			result = value->GetText();
			return !result.empty() || Fail(error,std::string("fire-simulation field '")+key+"' is empty");
		}

		bool ReadFloat(
			const RISECBOR64::Value& map,
			const char* key,
			double& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* value = Required(
				map,key,RISECBOR64::Value::Float64,error);
			if( !value ) return false;
			result = value->GetFloat();
			return std::isfinite(result) || Fail(error,std::string("fire-simulation field '")+key+"' is non-finite");
		}

		bool ReadFloatArray(
			const RISECBOR64::Value& value,
			std::vector<double>& result,
			std::string* error
			)
		{
			if( value.GetType() != RISECBOR64::Value::Array ) {
				return Fail(error,"fire-simulation numeric array has the wrong type");
			}
			result.clear();
			for( const RISECBOR64::Value& item : value.GetArray() ) {
				if( item.GetType() != RISECBOR64::Value::Float64 ||
					!std::isfinite(item.GetFloat()) ) {
					return Fail(error,"fire-simulation numeric array contains a non-binary64 value");
				}
				result.push_back(item.GetFloat());
			}
			return true;
		}

		bool ReadDomain(
			const RISECBOR64::Value& map,
			const char* key,
			double& minimum,
			double& maximum,
			std::string* error
			)
		{
			const RISECBOR64::Value* value = Required(
				map,key,RISECBOR64::Value::Array,error);
			std::vector<double> domain;
			if( !value || !ReadFloatArray(*value,domain,error) || domain.size() != 2 ) {
				return Fail(error,"fire-simulation domain must contain two binary64 endpoints");
			}
			minimum = domain[0];
			maximum = domain[1];
			return (minimum > 0.0 && minimum < maximum && std::isfinite(maximum-minimum)) ||
				Fail(error,"fire-simulation domain is not positive and ordered");
		}

		bool ReadNumber(
			const RISECBOR64::Value& value,
			double& result,
			std::string* error
			)
		{
			if( value.GetType() == RISECBOR64::Value::Float64 ) {
				result = value.GetFloat();
			} else if( value.GetType() == RISECBOR64::Value::UnsignedInteger ) {
				result = static_cast<double>(value.GetIntegerArgument());
			} else if( value.GetType() == RISECBOR64::Value::NegativeInteger ) {
				result = -1.0-static_cast<double>(value.GetIntegerArgument());
			} else {
				return Fail(error,"fire-simulation value is not numeric");
			}
			return std::isfinite(result) || Fail(error,"fire-simulation value is non-finite");
		}

		bool ValidateUncertainty(
			const RISECBOR64::Value& uncertainty,
			std::string* error
			)
		{
			std::string kind;
			if( !ReadText(uncertainty,"kind",kind,error) ) return false;
			const std::set<std::string> allowed = {
				"assumption_bound", "computed_range_from_input_sensitivity",
				"design_pinned_exact", "expanded_95", "measured_1sigma",
				"range", "synthetic_exact"
			};
			if( allowed.find(kind) == allowed.end() ) {
				return Fail(error,"fire-simulation uncertainty kind is outside the canonical enum");
			}
			const RISECBOR64::Value* magnitude = uncertainty.Find("magnitude");
			if( !magnitude || magnitude->GetType() == RISECBOR64::Value::Null ) {
				return Fail(error,"fire-simulation uncertainty magnitude is missing");
			}
			auto readInterval = [error]( const RISECBOR64::Value& encoded ) {
				std::vector<double> interval;
				return ReadFloatArray(encoded,interval,error) && interval.size() == 2 &&
					interval[0] <= interval[1];
			};
			if( kind == "design_pinned_exact" || kind == "synthetic_exact" ) {
				double number = 0.0;
				if( !ReadNumber(*magnitude,number,error) || number != 0.0 ) {
					return Fail(error,"fire-simulation exact uncertainty is not zero");
				}
			}
			if( kind == "range" || kind == "computed_range_from_input_sensitivity" ) {
				if( !readInterval(*magnitude) ) {
					return Fail(error,"fire-simulation range uncertainty magnitude is malformed");
				}
			}
			if( kind == "assumption_bound" ) {
				double number = 0.0;
				if( magnitude->GetType() == RISECBOR64::Value::Array ) {
					if( !readInterval(*magnitude) ) {
						return Fail(error,"fire-simulation assumption-bound interval is malformed");
					}
				} else if( !ReadNumber(*magnitude,number,error) || number < 0.0 ) {
					return Fail(error,"fire-simulation assumption-bound magnitude is malformed");
				}
			}
			if( kind == "expanded_95" || kind == "measured_1sigma" ) {
				double number = 0.0;
				if( magnitude->GetType() == RISECBOR64::Value::Text ) {
					if( magnitude->GetText().compare(0,7,"column:") != 0 ||
						magnitude->GetText().size() == 7 ) {
						return Fail(error,"fire-simulation measured uncertainty column reference is malformed");
					}
				} else if( !ReadNumber(*magnitude,number,error) || number < 0.0 ) {
					return Fail(error,"fire-simulation measured uncertainty magnitude is malformed");
				}
			}
			if( kind == "assumption_bound" || kind == "computed_range_from_input_sensitivity" ) {
				std::string basis;
				if( !ReadText(uncertainty,"basis",basis,error) ) {
					return Fail(error,"fire-simulation modeled uncertainty is missing its basis");
				}
			}
			return true;
		}

		bool ValidateProvenance(
			const RISECBOR64::Value& provenance,
			std::string* error
			)
		{
			std::string citation, locator, access;
			return ReadText(provenance,"citation",citation,error) &&
				ReadText(provenance,"locator",locator,error) &&
				ReadText(provenance,"access",access,error) &&
				Required(provenance,"secondary_source",RISECBOR64::Value::Boolean,error);
		}

		bool ValidateSHA256Text(
			const RISECBOR64::Value& map,
			const char* key,
			std::string* error
			)
		{
			std::string digest;
			if( !ReadText(map,key,digest,error) || digest.size() != 64 ) {
				return Fail(error,"fire-simulation source snapshot digest is malformed");
			}
			for( const char character : digest ) {
				if( !(character >= '0' && character <= '9') &&
					!(character >= 'a' && character <= 'f') ) {
					return Fail(error,"fire-simulation source snapshot digest is not lowercase hexadecimal");
				}
			}
			return true;
		}

		bool ValidateMetadataValue(
			const RISECBOR64::Value& metadata,
			std::string* error,
			const char* expectedPolicy = "reject"
			)
		{
			const RISECBOR64::Value* uncertainty = Required(
				metadata,"uncertainty",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* provenance = Required(
				metadata,"provenance",RISECBOR64::Value::Map,error);
			std::string applicability, policy;
			return uncertainty && provenance &&
				ValidateUncertainty(*uncertainty,error) &&
				ValidateProvenance(*provenance,error) &&
				ReadText(metadata,"applicability",applicability,error) &&
				ReadText(metadata,"out_of_domain_policy",policy,error) && policy == expectedPolicy;
		}

		bool ValidateTableMetadata(
			const RISECBOR64::Value& owner,
			std::string* error,
			const char* expectedPolicy = "reject"
			)
		{
			const RISECBOR64::Value* metadata = Required(
				owner,"table_metadata",RISECBOR64::Value::Map,error);
			return metadata && ValidateMetadataValue(*metadata,error,expectedPolicy);
		}

		bool HasUncertaintyKind(
			const RISECBOR64::Value& envelope,
			const char* expected,
			std::string* error
			)
		{
			const RISECBOR64::Value* uncertainty = Required(
				envelope,"uncertainty",RISECBOR64::Value::Map,error);
			std::string kind;
			return uncertainty && ReadText(*uncertainty,"kind",kind,error) &&
				(kind == expected || Fail(error,"fire-simulation uncertainty kind is not the required species kind"));
		}

		bool ValidateSchemaHeader(
			const RISECBOR64::Value& record,
			std::string* error,
			const std::uint64_t expectedSchemaVersion = 1u
			)
		{
			const RISECBOR64::Value* version = Required(
				record,"schema_version",RISECBOR64::Value::UnsignedInteger,error);
			if( !version || version->GetIntegerArgument() != expectedSchemaVersion ) {
				return Fail(error,"fire-simulation schema version is unsupported");
			}
			return ValidateSHA256Text(record,"source_snapshot_sha256",error);
		}

		bool ValidateMeasuredCondensedOrganics(
			const RISECBOR64::Value& record,
			std::string* error
			)
		{
			const RISECBOR64::Value* table = Required(
				record,"measured_condensed_organics",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* metadata = Required(
				record,"measured_condensed_organics_metadata",RISECBOR64::Value::Map,error);
			if( !table || !metadata || !ValidateMetadataValue(*metadata,error) ) return false;
			std::string formula, phase;
			const RISECBOR64::Value* columns = Required(
				*table,"columns",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* rows = Required(
				*table,"rows",RISECBOR64::Value::Array,error);
			if( !ReadText(*table,"formula",formula,error) || formula != "C6H10O5" ||
				!ReadText(*table,"phase",phase,error) || phase != "crystal_2" ||
				!columns || columns->GetArray().size() != 3 || !rows || rows->GetArray().empty() ) {
				return Fail(error,"fire-simulation measured condensed-organic table is malformed");
			}
			const char* expectedColumns[] = {"temperature_K", "cp_J_per_mol_K",
				"expanded_95_J_per_mol_K"};
			for( std::size_t i=0; i<3; ++i ) {
				if( columns->GetArray()[i].GetType() != RISECBOR64::Value::Text ||
					columns->GetArray()[i].GetText() != expectedColumns[i] ) {
					return Fail(error,"fire-simulation measured condensed-organic columns are malformed");
				}
			}
			double previousTemperature = 0.0;
			for( const RISECBOR64::Value& row : rows->GetArray() ) {
				std::vector<double> values;
				if( !ReadFloatArray(row,values,error) || values.size() != 3 ||
					values[0] <= previousTemperature || values[1] <= 0.0 || values[2] <= 0.0 ) {
					return Fail(error,"fire-simulation measured condensed-organic row is invalid");
				}
				previousTemperature = values[0];
			}
			std::vector<double> first, last;
			return (ReadFloatArray(rows->GetArray().front(),first,error) &&
				ReadFloatArray(rows->GetArray().back(),last,error) &&
				first[0] == 5.0 && last[0] == 370.0) ||
				Fail(error,"fire-simulation measured condensed-organic domain is not [5,370] K");
		}

		bool ValidateMissingThermochemistryRecords(
			const RISECBOR64::Value& record,
			std::string* error
			)
		{
			const RISECBOR64::Value* missing = Required(
				record,"missing_required_records",RISECBOR64::Value::Array,error);
			if( !missing || missing->GetArray().size() != 2 ) {
				return Fail(error,"fire-simulation missing-record stubs are incomplete");
			}
			const char* expectedSpecies[] = {
				"C6H10O5,levoglucosan", "C6H10O5,condensed-organics"
			};
			const char* expectedKinds[] = {
				"gas_species_thermochemistry", "condensed_species_thermochemistry"
			};
			const char* expectedRoles[] = {
				"condensable_vapor", "condensed_organic_aerosol_above_370K"
			};
			for( std::size_t index=0; index<2; ++index ) {
				const RISECBOR64::Value& stub = missing->GetArray()[index];
				std::string kind, species, role, status, policy;
				if( stub.GetType() != RISECBOR64::Value::Map || stub.GetMap().size() != 5 ||
					!ReadText(stub,"record_kind",kind,error) || kind != expectedKinds[index] ||
					!ReadText(stub,"species_id",species,error) || species != expectedSpecies[index] ||
					!ReadText(stub,"required_role",role,error) || role != expectedRoles[index] ||
					!ReadText(stub,"status",status,error) || status != "owner_gated_missing_record" ||
					!ReadText(stub,"failure_policy",policy,error) ||
						policy != "reject_consumers_requiring_species" ) {
					return Fail(error,"fire-simulation missing-record stub is malformed or contains placeholder data");
				}
			}
			return true;
		}

		bool ValidateIncrementFit(
			const RISECBOR64::Value& fit,
			std::string* error
			)
		{
			double slope = 0.0, maximum = 0.0, rSquared = 0.0;
			const RISECBOR64::Value* residuals = Required(
				fit,"adjacent_increment_residuals",RISECBOR64::Value::Array,error);
			std::vector<double> values;
			if( !ReadFloat(fit,"slope_per_CH2",slope,error) ||
				!ReadFloat(fit,"max_abs_adjacent_increment_residual",maximum,error) ||
				!ReadFloat(fit,"r_squared",rSquared,error) || maximum < 0.0 ||
				!residuals || !ReadFloatArray(*residuals,values,error) || values.size() != 4 ) {
				return Fail(error,"fire-simulation CH2 increment fit is malformed");
			}
			double verifiedMaximum = 0.0;
			for( const double value : values ) verifiedMaximum = std::max(verifiedMaximum,std::fabs(value));
			return (verifiedMaximum == maximum) ||
				Fail(error,"fire-simulation CH2 increment residual bound is false");
		}

		// Verifies the C25H52 n-pentacosane assumption_bound_certificate built by
		// least-squares CH2-increment extrapolation from NASA CEA C4-C8 alkanes.
		bool ValidatePentacosaneCertificate(
			const RISECBOR64::Value& species,
			std::string* error
			)
		{
			const RISECBOR64::Value* certificate = Required(
				species,"assumption_bound_certificate",RISECBOR64::Value::Map,error);
			if( !certificate ) return false;
			std::string derivation, basis, citation, lowExtension;
			double addedCH2 = 0.0, molecularWeightBound = 0.0;
			double formationBound = 0.0, cpBound = 0.0, hsBound = 0.0;
			const RISECBOR64::Value* sources = Required(
				*certificate,"source_species",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* segmentFits = Required(
				*certificate,"segment_increment_fits",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* molecularFit = Required(
				*certificate,"molecular_weight_increment_fit",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* formationFit = Required(
				*certificate,"formation_enthalpy_increment_fit",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* corroboration = Required(
				*certificate,"corroboration_only",RISECBOR64::Value::Map,error);
			if( !ReadText(*certificate,"derivation_kind",derivation,error) ||
				derivation != "nasa_cea_c4_c8_least_squares_ch2_increment_v1" ||
				!ReadFloat(*certificate,"added_CH2",addedCH2,error) || addedCH2 != 17.0 ||
				!ReadText(*certificate,"basis",basis,error) ||
				!ReadText(*certificate,"citation",citation,error) ||
				!ReadText(*certificate,"low_temperature_extension",lowExtension,error) ||
				!ReadFloat(*certificate,"molecular_weight_magnitude_kg_per_kmol",molecularWeightBound,error) ||
				!ReadFloat(*certificate,"formation_enthalpy_magnitude_J_per_kmol",formationBound,error) ||
				!ReadFloat(*certificate,"maximum_cp_magnitude_J_per_kg_K",cpBound,error) ||
				!ReadFloat(*certificate,"maximum_hs_magnitude_J_per_kg",hsBound,error) ||
				molecularWeightBound < 0.0 || formationBound <= 0.0 || cpBound <= 0.0 || hsBound <= 0.0 ||
				!sources || sources->GetArray().size() != 5 ||
				!segmentFits || segmentFits->GetArray().size() != 2 ||
				!molecularFit || !formationFit || !corroboration ) {
				return Fail(error,"fire-simulation pentacosane assumption certificate is malformed");
			}
			const char* expectedSources[] = {
				"C4H10,n-butane", "C5H12,n-pentane", "C6H14,n-hexane",
				"C7H16,n-heptane", "C8H18,n-octane"
			};
			for( std::size_t index=0; index<5; ++index ) {
				if( sources->GetArray()[index].GetType() != RISECBOR64::Value::Text ||
					sources->GetArray()[index].GetText() != expectedSources[index] ) {
					return Fail(error,"fire-simulation pentacosane increment source list is invalid");
				}
			}
			if( !ValidateIncrementFit(*molecularFit,error) ||
				!ValidateIncrementFit(*formationFit,error) ) return false;
			double verifiedMaximumCp = 0.0, verifiedMaximumHs = 0.0;
			for( std::size_t index=0; index<2; ++index ) {
				const RISECBOR64::Value& segment = segmentFits->GetArray()[index];
				const RISECBOR64::Value* coefficientFits = Required(
					segment,"coefficient_increment_fits",RISECBOR64::Value::Array,error);
				double residual = 0.0, propagatedCp = 0.0, propagatedHs = 0.0;
				std::vector<double> domain, sourceDomain;
				const RISECBOR64::Value* encodedDomain = Required(
					segment,"temperature_domain_K",RISECBOR64::Value::Array,error);
				const RISECBOR64::Value* encodedSourceDomain = Required(
					segment,"source_temperature_domain_K",RISECBOR64::Value::Array,error);
				if( !coefficientFits || coefficientFits->GetArray().size() != 9 ||
					!encodedDomain || !ReadFloatArray(*encodedDomain,domain,error) || domain.size() != 2 ||
					!encodedSourceDomain || !ReadFloatArray(*encodedSourceDomain,sourceDomain,error) ||
					sourceDomain.size() != 2 ||
					!ReadFloat(segment,"certified_max_abs_cp_increment_residual_over_R",residual,error) ||
					!ReadFloat(segment,"propagated_17_CH2_cp_bound_J_per_kg_K",propagatedCp,error) ||
					!ReadFloat(segment,"propagated_17_CH2_hs_bound_J_per_kg",propagatedHs,error) ||
					residual <= 0.0 || propagatedCp <= 0.0 || propagatedHs <= 0.0 ||
					domain[0] != (index == 0 ? 200.0 : 1000.0) || domain[1] != (index == 0 ? 1000.0 : 6000.0) ||
					sourceDomain[0] != (index == 0 ? 300.0 : 1000.0) ||
					sourceDomain[1] != (index == 0 ? 1000.0 : 6000.0) ) {
					return Fail(error,"fire-simulation pentacosane segment-fit certificate is malformed");
				}
				for( const RISECBOR64::Value& fit : coefficientFits->GetArray() ) {
					if( !ValidateIncrementFit(fit,error) ) return false;
				}
				verifiedMaximumCp = std::max(verifiedMaximumCp,propagatedCp);
				verifiedMaximumHs = std::max(verifiedMaximumHs,propagatedHs);
			}
			std::string repository, revision, licenseStatus, method;
			double cpDifference = 0.0, formationDifference = 0.0;
			if( verifiedMaximumCp != cpBound || verifiedMaximumHs != hsBound ||
				!ReadText(*corroboration,"repository",repository,error) ||
					repository != "https://github.com/ReactionMechanismGenerator/RMG-database" ||
				!ReadText(*corroboration,"revision",revision,error) ||
					revision != "fc7bb138f9380f1274cc9645ef6586c83dda450e" ||
				!ReadText(*corroboration,"license_status",licenseStatus,error) ||
					licenseStatus != "no repository license found; no bytes committed and no RMG value used as an operational source" ||
				!ReadText(*corroboration,"method",method,error) ||
					method != "Benson Cs-CsHHH and Cs-CsCsHH group-additivity comparison" ||
				!ReadFloat(*corroboration,"maximum_relative_cp_difference_300_to_1000K",cpDifference,error) ||
				!ReadFloat(*corroboration,"relative_formation_enthalpy_difference_at_298p15K",formationDifference,error) ||
				cpDifference < 0.0 || formationDifference < 0.0 ) {
				return Fail(error,"fire-simulation pentacosane corroboration certificate is invalid");
			}
			return true;
		}

		bool ReadEnvelope(
			const RISECBOR64::Value& map,
			const char* key,
			double& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* envelope = Required(
				map,key,RISECBOR64::Value::Map,error);
			if( !envelope ) return false;
			const RISECBOR64::Value* value = envelope->Find("value");
			const RISECBOR64::Value* uncertainty = Required(
				*envelope,"uncertainty",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* provenance = Required(
				*envelope,"provenance",RISECBOR64::Value::Map,error);
			std::string applicability;
			return value && ReadNumber(*value,result,error) && uncertainty && provenance &&
				ValidateUncertainty(*uncertainty,error) &&
				ValidateProvenance(*provenance,error) &&
				ReadText(*envelope,"applicability",applicability,error);
		}

		bool ReadTextEnvelope(
			const RISECBOR64::Value& map,
			const char* key,
			std::string& result,
			std::string* error
			)
		{
			const RISECBOR64::Value* envelope = Required(
				map,key,RISECBOR64::Value::Map,error);
			if( !envelope ) return false;
			const RISECBOR64::Value* uncertainty = Required(
				*envelope,"uncertainty",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* provenance = Required(
				*envelope,"provenance",RISECBOR64::Value::Map,error);
			std::string applicability;
			return ReadText(*envelope,"value",result,error) && uncertainty && provenance &&
				ValidateUncertainty(*uncertainty,error) &&
				ValidateProvenance(*provenance,error) &&
				ReadText(*envelope,"applicability",applicability,error);
		}

		bool ReadBlockers(
			const RISECBOR64::Value& record,
			std::vector<std::string>& blockers,
			std::string* error
			)
		{
			const RISECBOR64::Value* value = Required(
				record,"predictive_blockers",RISECBOR64::Value::Array,error);
			if( !value ) return false;
			blockers.clear();
			std::set<std::string> unique;
			for( const RISECBOR64::Value& item : value->GetArray() ) {
				if( item.GetType() != RISECBOR64::Value::Text || item.GetText().empty() ||
					!unique.insert(item.GetText()).second ) {
					return Fail(error,"fire-simulation predictive blocker list is malformed");
				}
				blockers.push_back(item.GetText());
			}
			return !blockers.empty() ||
				Fail(error,"preview-only fire-simulation record has no predictive blocker");
		}

		// ------------------------------------------------------------------
		// NASA-9 polynomials, PCHIP transport curves, and bicubic opacity math
		// ------------------------------------------------------------------
		// Evaluates NASA-9 cp/R = a0*T^-2 + a1*T^-1 + a2 + a3*T + ... + a6*T^4.
		double CpOverR( const double* a, const double temperatureK )
		{
			return a[0]/(temperatureK*temperatureK)+a[1]/temperatureK+a[2]+
				a[3]*temperatureK+a[4]*temperatureK*temperatureK+
				a[5]*temperatureK*temperatureK*temperatureK+
				a[6]*temperatureK*temperatureK*temperatureK*temperatureK;
		}

		// d(cp/R)/dT of a NASA-9 segment and the magnitude of its terms (for tolerances).
		double CpOverRDerivative( const double* a, const double t )
		{
			return -2.0*a[0]/(t*t*t)-a[1]/(t*t)+a[3]+2.0*a[4]*t+3.0*a[5]*t*t+4.0*a[6]*t*t*t;
		}

		double CpOverRDerivativeMagnitude( const double* a, const double t )
		{
			return 2.0*std::fabs(a[0])/(t*t*t)+std::fabs(a[1])/(t*t)+std::fabs(a[3])+
				2.0*std::fabs(a[4])*t+3.0*std::fabs(a[5])*t*t+4.0*std::fabs(a[6])*t*t*t;
		}

		double CpOverRMagnitude( const double* a, const double t )
		{
			return std::fabs(a[0])/(t*t)+std::fabs(a[1])/t+std::fabs(a[2])+std::fabs(a[3])*t+
				std::fabs(a[4])*t*t+std::fabs(a[5])*t*t*t+std::fabs(a[6])*t*t*t*t;
		}

		double CpDerivativeBound(
			const double* a,
			const double minimumK,
			const double maximumK
			)
		{
			return 2.0*std::fabs(a[0])/(minimumK*minimumK*minimumK)+
				std::fabs(a[1])/(minimumK*minimumK)+std::fabs(a[3])+
				2.0*std::fabs(a[4])*maximumK+
				3.0*std::fabs(a[5])*maximumK*maximumK+
				4.0*std::fabs(a[6])*maximumK*maximumK*maximumK;
		}

		// Computes a conservative lower bound on cp(T) (J/(kg*K)) over a segment by
		// partitioning into <= 65536 subintervals, subtracting 0.5*h*max|d(cp/R)/dT|,
		// and stepping one ULP downward.
		double CertifiedCpLower(
			const FireThermochemistrySegment& segment,
			const double molecularWeight
			)
		{
			const double span = segment.temperatureMaxK-segment.temperatureMinK;
			const std::size_t intervalCount = static_cast<std::size_t>(
				std::min(65536.0,std::max(1.0,std::ceil(span))));
			double minimum = std::numeric_limits<double>::max();
			for( std::size_t interval=0; interval<intervalCount; ++interval ) {
				const double lower = segment.temperatureMinK+
					span*static_cast<double>(interval)/static_cast<double>(intervalCount);
				const double upper = interval+1 == intervalCount ? segment.temperatureMaxK :
					segment.temperatureMinK+span*static_cast<double>(interval+1)/
					static_cast<double>(intervalCount);
				const double midpoint = 0.5*(lower+upper);
				const double cpOverR = CpOverR(segment.coefficients,midpoint);
				const double derivativeBound = CpDerivativeBound(
					segment.coefficients,lower,upper);
				if( !std::isfinite(cpOverR) || !std::isfinite(derivativeBound) ) {
					return std::numeric_limits<double>::quiet_NaN();
				}
				const double bound = cpOverR-
					derivativeBound*0.5*(upper-lower);
				const double scaled = bound*kUniversalGasConstantJPerKMolK/molecularWeight;
				if( !std::isfinite(scaled) ) return std::numeric_limits<double>::quiet_NaN();
				minimum = std::min(minimum,scaled);
			}
			return std::nextafter(minimum,-std::numeric_limits<double>::infinity());
		}

		// Replay of the Phase 3 V2 cp lower bound (tools/generate_fire_simulation_records.py
		// _certified_cp_lower_v2): min(65536, max(1, ceil(64*span))) equal subintervals,
		// so h = span/count is 1/64 K or less only for spans up to 1024 K (the cap of
		// 65536 subintervals widens h on longer segments, e.g. 4000/65536 K on
		// [1000, 5000] K).  Each subinterval is bounded by cp(midpoint) minus half its
		// width times a derivative bound taken in the centred basis (bounding absolute
		// powers of T destroys the cancellations of the H2O(l) Hermite bridge).  The
		// replay is a binary64 re-evaluation, not a rigorous enclosure: `slack` returns
		// the forward-error allowance (term magnitudes) at the subinterval attaining the
		// minimum, so the loader accepts the generator's value without bit identity.
		std::size_t CertifiedCpLowerV2IntervalCount( const double span )
		{
			return static_cast<std::size_t>(std::min(65536.0,std::max(1.0,std::ceil(span*64.0))));
		}

		double CertifiedCpLowerV2(
			const FireThermochemistrySegment& segment,
			const double molecularWeight,
			double& slack
			)
		{
			const double* a = segment.coefficients;
			const double lo = segment.temperatureMinK, hi = segment.temperatureMaxK;
			const std::size_t intervalCount = CertifiedCpLowerV2IntervalCount(hi-lo);
			const double scale = kUniversalGasConstantJPerKMolK/molecularWeight;
			double minimum = std::numeric_limits<double>::max();
			slack = 0.0;
			for( std::size_t interval=0; interval<intervalCount; ++interval ) {
				const double lower = lo+(hi-lo)*static_cast<double>(interval)/
					static_cast<double>(intervalCount);
				const double upper = lo+(hi-lo)*static_cast<double>(interval+1)/
					static_cast<double>(intervalCount);
				const double midpoint = (lower+upper)*0.5;
				const double radius = (upper-lower)*0.5;
				const double m = midpoint;
				const double polynomial[4] = {
					a[3]+2.0*a[4]*m+3.0*a[5]*m*m+4.0*a[6]*m*m*m,
					2.0*a[4]+6.0*a[5]*m+12.0*a[6]*m*m,
					3.0*a[5]+12.0*a[6]*m,
					4.0*a[6]
				};
				double derivativeBound = 2.0*std::fabs(a[0])/(lower*lower*lower)+
					std::fabs(a[1])/(lower*lower);
				double radiusPower = 1.0;
				for( std::size_t degree=0; degree<4; ++degree ) {
					derivativeBound += std::fabs(polynomial[degree])*radiusPower;
					radiusPower *= radius;
				}
				const double cpOverR = CpOverR(a,midpoint);
				const double bound = cpOverR-derivativeBound*(upper-lower)*0.5;
				if( !std::isfinite(cpOverR) || !std::isfinite(derivativeBound) ||
					!std::isfinite(bound*scale) ) {
					return std::numeric_limits<double>::quiet_NaN();
				}
				// Magnitude of every evaluated term: the forward-error allowance.
				const double magnitude = std::fabs(a[0])/(m*m)+std::fabs(a[1])/m+
					std::fabs(a[2])+std::fabs(a[3])*m+std::fabs(a[4])*m*m+
					std::fabs(a[5])*m*m*m+std::fabs(a[6])*m*m*m*m+
					(std::fabs(a[3])+2.0*std::fabs(a[4])*m+3.0*std::fabs(a[5])*m*m+
						4.0*std::fabs(a[6])*m*m*m+derivativeBound)*radius;
				if( bound*scale < minimum ) {
					minimum = bound*scale;
					slack = magnitude*scale;
				}
			}
			return std::nextafter(minimum,-std::numeric_limits<double>::infinity());
		}

		double CpAntiderivativeOverR( const double* a, const double temperatureK )
		{
			return -a[0]/temperatureK+a[1]*std::log(temperatureK)+a[2]*temperatureK+
				a[3]*temperatureK*temperatureK/2.0+
				a[4]*temperatureK*temperatureK*temperatureK/3.0+
				a[5]*temperatureK*temperatureK*temperatureK*temperatureK/4.0+
				a[6]*temperatureK*temperatureK*temperatureK*temperatureK*temperatureK/5.0;
		}

		const FireThermochemistrySegment* FindSegment(
			const FireThermochemistrySpecies& species,
			const double temperatureK
			)
		{
			for( std::size_t i=0; i<species.segments.size(); ++i ) {
				const FireThermochemistrySegment& segment = species.segments[i];
				if( temperatureK >= segment.temperatureMinK &&
					(temperatureK < segment.temperatureMaxK ||
					 (i+1 == species.segments.size() && temperatureK == segment.temperatureMaxK)) ) {
					return &segment;
				}
			}
			return 0;
		}

		std::vector<double> PCHIPSlopes(
			const std::vector<double>& x,
			const std::vector<double>& y
			)
		{
			const std::size_t count = x.size();
			std::vector<double> h(count-1), delta(count-1), slopes(count,0.0);
			for( std::size_t i=0; i+1<count; ++i ) {
				h[i] = x[i+1]-x[i];
				delta[i] = (y[i+1]-y[i])/h[i];
			}
			if( count == 2 ) {
				slopes[0] = delta[0];
				slopes[1] = delta[0];
				return slopes;
			}
			for( std::size_t i=1; i+1<count; ++i ) {
				if( delta[i-1]*delta[i] > 0.0 ) {
					const double w1 = 2.0*h[i]+h[i-1];
					const double w2 = h[i]+2.0*h[i-1];
					slopes[i] = (w1+w2)/(w1/delta[i-1]+w2/delta[i]);
				}
			}
			auto endpoint = []( const double h0, const double h1,
				const double d0, const double d1 ) {
				double value = ((2.0*h0+h1)*d0-h0*d1)/(h0+h1);
				if( value*d0 <= 0.0 ) return 0.0;
				if( d0*d1 < 0.0 && std::fabs(value) > std::fabs(3.0*d0) ) return 3.0*d0;
				return value;
			};
			slopes.front() = endpoint(h[0],h[1],delta[0],delta[1]);
			slopes.back() = endpoint(h[count-2],h[count-3],delta[count-2],delta[count-3]);
			return slopes;
		}

		// Loads and verifies a PCHIP viscosity/conductivity curve (column 1 or 2)
		// including slope agreement (within 64*eps) and quadratic derivative enclosures.
		bool LoadCurve(
			const RISECBOR64::Value& model,
			const std::size_t valueColumn,
			DifferentiableSpectrum& result,
			std::string* error,
			const char* expectedPolicy = "reject"
			)
		{
			std::string kind;
			if( !ReadText(model,"kind",kind,error) || kind != "pchip_monotone_c1_v1" ) {
				return Fail(error,"fire-simulation transport curve kind is unsupported");
			}
			const RISECBOR64::Value* encodedValueColumn = Required(
				model,"value_column",RISECBOR64::Value::UnsignedInteger,error);
			const RISECBOR64::Value* columns = Required(
				model,"columns",RISECBOR64::Value::Array,error);
			if( !encodedValueColumn || encodedValueColumn->GetIntegerArgument() != valueColumn ||
				!columns || columns->GetArray().size() != 3 ||
				columns->GetArray()[0].GetType() != RISECBOR64::Value::Text ||
				columns->GetArray()[0].GetText() != "temperature_K" ||
				columns->GetArray()[valueColumn].GetType() != RISECBOR64::Value::Text ) {
				return Fail(error,"fire-simulation transport table columns are malformed");
			}
			const char* expectedValueColumn = valueColumn == 1 ? "viscosity_Pa_s" :
				"conductivity_W_m_K";
			if( columns->GetArray()[valueColumn].GetText() != expectedValueColumn ||
				!ValidateTableMetadata(model,error,expectedPolicy) ) return false;
			const RISECBOR64::Value* rows = Required(model,"rows",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* interpolation = Required(
				model,"interpolation",RISECBOR64::Value::Map,error);
			if( !rows || !interpolation || rows->GetArray().size() < 2 ) return false;
			std::vector<double> x, y;
			for( const RISECBOR64::Value& row : rows->GetArray() ) {
				std::vector<double> fields;
				if( !ReadFloatArray(row,fields,error) || fields.size() != 3 || valueColumn >= fields.size() ||
					fields[valueColumn] <= 0.0 ) {
					return Fail(error,"fire-simulation transport table row is invalid");
				}
				x.push_back(fields[0]);
				y.push_back(fields[valueColumn]);
			}
			for( std::size_t i=1; i<x.size(); ++i ) {
				if( x[i] <= x[i-1] ) {
					return Fail(error,"fire-simulation transport temperatures are not strictly ordered");
				}
			}
			std::vector<double> slopes;
			const RISECBOR64::Value* encodedSlopes = Required(
				*interpolation,"slopes",RISECBOR64::Value::Array,error);
			if( !encodedSlopes || !ReadFloatArray(*encodedSlopes,slopes,error) || slopes.size() != x.size() ) {
				return Fail(error,"fire-simulation PCHIP slope count mismatch");
			}
			const std::vector<double> expected = PCHIPSlopes(x,y);
			for( std::size_t i=0; i<slopes.size(); ++i ) {
				const double tolerance = 64.0*std::numeric_limits<double>::epsilon()*
					std::max(1.0,std::fabs(expected[i]));
				if( std::fabs(slopes[i]-expected[i]) > tolerance ) {
					return Fail(error,"fire-simulation PCHIP slope does not match its table");
				}
			}
			const RISECBOR64::Value* encodedEnclosures = Required(
				*interpolation,"derivative_enclosures",RISECBOR64::Value::Array,error);
			if( !encodedEnclosures || encodedEnclosures->GetArray().size()+1 != x.size() ) {
				return Fail(error,"fire-simulation derivative enclosure count mismatch");
			}
			std::vector<SpectralDerivativeEnclosure> enclosures;
			for( std::size_t i=0; i+1<x.size(); ++i ) {
				std::vector<double> fields;
				if( !ReadFloatArray(encodedEnclosures->GetArray()[i],fields,error) || fields.size() != 4 ||
					fields[0] != x[i] || fields[1] != x[i+1] || fields[2] > fields[3] ) {
					return Fail(error,"fire-simulation derivative enclosure is invalid");
				}
				const double h = x[i+1]-x[i];
				const double a = 6.0*(y[i]-y[i+1])/h+3.0*(slopes[i]+slopes[i+1]);
				const double b = 6.0*(y[i+1]-y[i])/h-4.0*slopes[i]-2.0*slopes[i+1];
				auto derivative = [a,b,&slopes,i]( const double t ) {
					return (a*t+b)*t+slopes[i];
				};
				double verifiedMinimum = std::min(derivative(0.0),derivative(1.0));
				double verifiedMaximum = std::max(derivative(0.0),derivative(1.0));
				if( a != 0.0 ) {
					const double stationary = -b/(2.0*a);
					if( stationary > 0.0 && stationary < 1.0 ) {
						verifiedMinimum = std::min(verifiedMinimum,derivative(stationary));
						verifiedMaximum = std::max(verifiedMaximum,derivative(stationary));
					}
				}
				const double tolerance = 128.0*std::numeric_limits<double>::epsilon()*
					std::max({1.0,std::fabs(verifiedMinimum),std::fabs(verifiedMaximum)});
				if( fields[2] > verifiedMinimum+tolerance ||
					fields[3] < verifiedMaximum-tolerance ) {
					return Fail(error,"fire-simulation derivative enclosure is false");
				}
				enclosures.push_back({fields[0],fields[1],fields[2],fields[3]});
			}
			return result.Initialize(x,y,slopes,enclosures,error);
		}

		double SmallBinomial( const unsigned int n, const unsigned int k )
		{
			static const double values[5][5] = {
				{1,0,0,0,0}, {1,1,0,0,0}, {1,2,1,0,0},
				{1,3,3,1,0}, {1,4,6,4,1}
			};
			return k <= n && n <= 4 ? values[n][k] : 0.0;
		}

		// Transforms 2x2 corner (f, f_Tg, f_Tr, f_TgTr) values into a 4x4 bicubic
		// Hermite monomial coefficient matrix over normalized [0, 1]^2 cell coords.
		void BicubicCoefficients(
			const double corners[2][2][4],
			const double gasSpacing,
			const double radiationSpacing,
			double result[4][4]
			)
		{
			const double h[4][4] = {
				{1,0,0,0}, {0,0,1,0}, {-3,3,-2,-1}, {2,-2,1,1}
			};
			double geometry[4][4] = {
				{corners[0][0][0],corners[0][1][0],radiationSpacing*corners[0][0][2],radiationSpacing*corners[0][1][2]},
				{corners[1][0][0],corners[1][1][0],radiationSpacing*corners[1][0][2],radiationSpacing*corners[1][1][2]},
				{gasSpacing*corners[0][0][1],gasSpacing*corners[0][1][1],gasSpacing*radiationSpacing*corners[0][0][3],gasSpacing*radiationSpacing*corners[0][1][3]},
				{gasSpacing*corners[1][0][1],gasSpacing*corners[1][1][1],gasSpacing*radiationSpacing*corners[1][0][3],gasSpacing*radiationSpacing*corners[1][1][3]}
			};
			double temporary[4][4] = {};
			for( unsigned int i=0; i<4; ++i ) {
				for( unsigned int j=0; j<4; ++j ) {
					for( unsigned int k=0; k<4; ++k ) temporary[i][j] += h[i][k]*geometry[k][j];
				}
			}
			for( unsigned int i=0; i<4; ++i ) {
				for( unsigned int j=0; j<4; ++j ) {
					result[i][j] = 0.0;
					for( unsigned int k=0; k<4; ++k ) result[i][j] += temporary[i][k]*h[j][k];
				}
			}
		}

		// Converts the chosen partial derivative polynomial into the Bernstein basis
		// so its control points give an outward-rounded [min, max] enclosure over [0,1]^2.
		void BicubicDerivativeBounds(
			const double coefficients[4][4],
			const double spacing,
			const bool gasDerivative,
			double& minimum,
			double& maximum
			)
		{
			const unsigned int degreeGas = gasDerivative ? 2 : 3;
			const unsigned int degreeRadiation = gasDerivative ? 3 : 2;
			minimum = std::numeric_limits<double>::max();
			maximum = -std::numeric_limits<double>::max();
			for( unsigned int k=0; k<=degreeGas; ++k ) {
				for( unsigned int ell=0; ell<=degreeRadiation; ++ell ) {
					double control = 0.0;
					for( unsigned int i=0; i<=k; ++i ) {
						for( unsigned int j=0; j<=ell; ++j ) {
							const double power = gasDerivative ?
								(i+1)*coefficients[i+1][j]/spacing :
								(j+1)*coefficients[i][j+1]/spacing;
							control += power*SmallBinomial(k,i)/SmallBinomial(degreeGas,i)*
								SmallBinomial(ell,j)/SmallBinomial(degreeRadiation,j);
						}
					}
					minimum = std::min(minimum,control);
					maximum = std::max(maximum,control);
				}
			}
			minimum = std::nextafter(minimum,-std::numeric_limits<double>::infinity());
			maximum = std::nextafter(maximum,std::numeric_limits<double>::infinity());
		}

		std::size_t OpacityCellIndex(
			const std::vector<double>& axis,
			const double value
			)
		{
			if( value == axis.back() ) return axis.size()-2;
			return static_cast<std::size_t>(std::upper_bound(axis.begin(),axis.end(),value)-axis.begin()-1);
		}

		template<class Record>
		Record LoadEmbedded(
			const unsigned char* bytes,
			const std::size_t size,
			const char* expectedId
			)
		{
			Record result;
			std::string error;
			const RISECBOR64::Bytes encoded(bytes,bytes+size);
			if( !result.LoadCanonicalRecord(encoded,&error) || result.RecordId() != expectedId ) {
				return Record();
			}
			return result;
		}

		// The embedded Phase 3 V2 records, loaded through the V2-only path.
		template<class Record>
		Record LoadEmbeddedV2(
			const unsigned char* bytes,
			const std::size_t size,
			const char* expectedId
			)
		{
			Record result;
			std::string error;
			const RISECBOR64::Bytes encoded(bytes,bytes+size);
			if( !result.LoadCanonicalRecord(encoded,&error,FireRecordSchema::V2) ||
				result.RecordId() != expectedId ) {
				return Record();
			}
			return result;
		}

		bool SchemaAdmitted( const FireRecordSchema schema, const unsigned int version )
		{
			return schema == FireRecordSchema::Any || static_cast<unsigned int>(schema) == version;
		}
	}

	// ==================================================================
	// FireCertifiedNullspace: orthogonal projection N * (N^T * input)
	// ==================================================================
	bool FireCertifiedNullspace::Project(
		const std::vector<double>& input,
		std::vector<double>& output,
		std::string* error
		) const
	{
		output.assign(stateDimension,0.0);
		if( !Project(input.data(),input.size(),output.data(),output.size(),error) ) {
			output.clear();
			return false;
		}
		return true;
	}

	bool FireCertifiedNullspace::Project(
		const double* input,
		const std::size_t inputCount,
		double* output,
		const std::size_t outputCount,
		std::string* error
		) const
	{
		if( stateDimension == 0 || nullity == 0 ||
			!input || !output || inputCount != stateDimension ||
			outputCount != stateDimension ||
			orthonormalBasis.size() != stateDimension*nullity ) {
			return Fail(error,"fire-simulation nullspace projection dimensions are invalid");
		}
		// The adopted methane records have tiny fixed nullities.  Keep the hot
		// face path allocation-free while retaining a fail-closed general fallback.
		double fixedCoordinates[16] = {};
		std::vector<double> dynamicCoordinates;
		double* coordinates=fixedCoordinates;
		if( nullity > 16 ) {
			dynamicCoordinates.assign(nullity,0.0);
			coordinates=dynamicCoordinates.data();
		}
		for( std::size_t column=0; column<nullity; ++column ) {
			for( std::size_t row=0; row<stateDimension; ++row ) {
				if( !std::isfinite(input[row]) ) {
					return Fail(error,"fire-simulation nullspace projection input is non-finite");
				}
				coordinates[column] += orthonormalBasis[row*nullity+column]*input[row];
			}
		}
		for( std::size_t row=0; row<stateDimension; ++row ) {
			output[row]=0.0;
			for( std::size_t column=0; column<nullity; ++column ) {
				output[row] += orthonormalBasis[row*nullity+column]*coordinates[column];
			}
			if( !std::isfinite(output[row]) ) {
				return Fail(error,"fire-simulation nullspace projection overflowed");
			}
		}
		return true;
	}

	namespace
	{
		bool ReadMethaneThermochemistrySpecies(
			const RISECBOR64::Value& encoded,
			const std::string& expectedId,
			const double commonMinimum,
			const double commonMaximum,
			const double referenceTemperature,
			FireThermochemistrySpecies& species,
			std::string* error,
			const unsigned int schemaVersion = 1u,
			std::size_t* certificateWork = 0
			)
		{
			const bool isV2 = schemaVersion == 2u;
			std::string phase, modelKind;
			const RISECBOR64::Value* molecularWeightEnvelope = Required(
				encoded,"molecular_weight_kg_per_kmol",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* formationEnthalpyEnvelope = Required(
				encoded,"formation_enthalpy_J_per_kmol_298p15K",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* model = Required(
				encoded,"cp_hs_model",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* segments = model ? Required(
				*model,"segments",RISECBOR64::Value::Array,error) : 0;
			double modelMinimum = 0.0, modelMaximum = 0.0, modelReference = 0.0;
			if( !molecularWeightEnvelope || !formationEnthalpyEnvelope || !model || !segments ||
				segments->GetArray().empty() || segments->GetArray().size() > 64 ||
				!ReadText(encoded,"species_id",species.id,error) || species.id != expectedId ||
				!ReadText(encoded,"phase",phase,error) ||
				phase != (expectedId == "C(gr)" ? "aerosol_solid" :
					(isV2 && expectedId == "H2O(l)") ? "aerosol_liquid" : "gas") ||
				!ReadEnvelope(encoded,"molecular_weight_kg_per_kmol",
					species.molecularWeightKGPerKMol,error) ||
				!ReadEnvelope(encoded,"formation_enthalpy_J_per_kmol_298p15K",
					species.formationEnthalpyJPerKMol,error) ||
				species.molecularWeightKGPerKMol <= 0.0 ||
				!ReadText(*model,"kind",modelKind,error) ||
				modelKind != "nasa9_cp_with_continuous_integrated_hs_v1" ||
				!ReadDomain(*model,"temperature_domain_K",modelMinimum,modelMaximum,error) ||
				!ReadFloat(*model,"reference_temperature_K",modelReference,error) ||
				modelMinimum != commonMinimum || modelMaximum != commonMaximum ||
				modelReference != referenceTemperature || !ValidateTableMetadata(*model,error) ) {
				return Fail(error,"methane thermochemistry species metadata is invalid");
			}
			if( isV2 ) {
				std::string subdivisionRule;
				if( !ReadText(*model,"certificate_subdivision_rule",subdivisionRule,error) ||
					subdivisionRule != "min(65536,max(1,ceil(span_K*64)))" ) {
					return Fail(error,"V2 thermochemistry cp lower-bound subdivision rule is not min(65536,ceil(64 span))");
				}
			}
			species.segments.clear();
			for( const RISECBOR64::Value& encodedSegment : segments->GetArray() ) {
				FireThermochemistrySegment segment = {};
				std::vector<double> coefficients;
				const RISECBOR64::Value* encodedCoefficients = Required(
					encodedSegment,"coefficients",RISECBOR64::Value::Array,error);
				if( !encodedCoefficients ||
					!ReadFloat(encodedSegment,"temperature_min_K",segment.temperatureMinK,error) ||
					!ReadFloat(encodedSegment,"temperature_max_K",segment.temperatureMaxK,error) ||
					!ReadFloat(encodedSegment,"hs_offset_J_per_kg",
						segment.sensibleEnthalpyOffsetJPerKG,error) ||
					!ReadFloat(encodedSegment,"certified_cp_lower_J_per_kg_K",
						segment.certifiedCpLowerJPerKGK,error) ||
					!ReadFloatArray(*encodedCoefficients,coefficients,error) || coefficients.size() != 9 ||
					segment.temperatureMinK >= segment.temperatureMaxK ||
					segment.temperatureMinK < commonMinimum ||
					segment.temperatureMaxK > commonMaximum ||
					segment.certifiedCpLowerJPerKGK <= 0.0 ) {
					return Fail(error,"methane thermochemistry segment is invalid");
				}
				for( std::size_t coefficient=0; coefficient<7; ++coefficient ) {
					segment.coefficients[coefficient] = coefficients[coefficient];
				}
				double evaluationSlack = 0.0;
				if( isV2 ) {
					// Appendix A §2.1: the V2 certificate work is capped at 16,000,000 subintervals.
					const std::size_t segmentWork = CertifiedCpLowerV2IntervalCount(
						segment.temperatureMaxK-segment.temperatureMinK);
					if( !certificateWork || *certificateWork > 16000000u-segmentWork ) {
						return Fail(error,"V2 thermochemistry cp certificate work budget is exceeded");
					}
					*certificateWork += segmentWork;
				}
				const double verifiedLower = isV2 ?
					CertifiedCpLowerV2(segment,species.molecularWeightKGPerKMol,evaluationSlack) :
					CertifiedCpLower(segment,species.molecularWeightKGPerKMol);
				const double tolerance = 128.0*std::numeric_limits<double>::epsilon()*
					std::max(1.0,std::max(std::fabs(verifiedLower),evaluationSlack));
				if( !std::isfinite(verifiedLower) ||
					segment.certifiedCpLowerJPerKGK > verifiedLower+tolerance ) {
					return Fail(error,"methane cp lower-bound certificate is false");
				}
				species.segments.push_back(segment);
			}
			if( species.segments.front().temperatureMinK != commonMinimum ||
				species.segments.back().temperatureMaxK != commonMaximum ) {
				return Fail(error,"methane thermochemistry species does not span its domain");
			}
			const double enthalpyScale = kUniversalGasConstantJPerKMolK/
				species.molecularWeightKGPerKMol;
			for( std::size_t index=0; index<species.segments.size(); ++index ) {
				const FireThermochemistrySegment& segment = species.segments[index];
				const double hMinimum = enthalpyScale*CpAntiderivativeOverR(
					segment.coefficients,segment.temperatureMinK)+
					segment.sensibleEnthalpyOffsetJPerKG;
				const double hMaximum = enthalpyScale*CpAntiderivativeOverR(
					segment.coefficients,segment.temperatureMaxK)+
					segment.sensibleEnthalpyOffsetJPerKG;
				if( !std::isfinite(hMinimum) || !std::isfinite(hMaximum) ) {
					return Fail(error,"methane sensible enthalpy endpoint is non-finite");
				}
				if( index ) {
					const FireThermochemistrySegment& left = species.segments[index-1];
					if( left.temperatureMaxK != segment.temperatureMinK ) {
						return Fail(error,"methane thermochemistry segment has a gap");
					}
					const double hLeft = enthalpyScale*CpAntiderivativeOverR(
						left.coefficients,left.temperatureMaxK)+left.sensibleEnthalpyOffsetJPerKG;
					const double hRight = enthalpyScale*CpAntiderivativeOverR(
						segment.coefficients,segment.temperatureMinK)+
						segment.sensibleEnthalpyOffsetJPerKG;
					if( !std::isfinite(hLeft) || !std::isfinite(hRight) ||
						std::fabs(hLeft-hRight) > 1.0e-8*std::max(1.0,std::fabs(hLeft)) ) {
						return Fail(error,"methane sensible enthalpy is discontinuous");
					}
				}
			}
			if( isV2 ) {
				// Appendix A §2.1: a [250, 300] K V2-only continuation below a source fit
				// that starts at 300 K is declared, never claimed as a source fit, and C1
				// at 300 K; the linear kind is cp = c0 + c1 T.
				const RISECBOR64::Value* continuation = encoded.Find("v2_continuation");
				if( continuation ) {
					std::string continuationKind;
					double domainMinimum = 0.0, domainMaximum = 0.0;
					const RISECBOR64::Value* sourceFit = Required(*continuation,
						"source_fit_below_300K",RISECBOR64::Value::Boolean,error);
					if( continuation->GetType() != RISECBOR64::Value::Map || !sourceFit ||
						sourceFit->GetBoolean() ||
						!ReadText(*continuation,"kind",continuationKind,error) ||
						(continuationKind != "linear_cp_c1_at_300K_v1" &&
							continuationKind != "fixed_mole_mixture_of_component_continuations_v1") ||
						!ReadDomain(*continuation,"domain_K",domainMinimum,domainMaximum,error) ||
						domainMinimum != 250.0 || domainMaximum != 300.0 ||
						species.segments.size() < 2u ||
						species.segments[0].temperatureMinK != 250.0 ||
						species.segments[0].temperatureMaxK != 300.0 ) {
						return Fail(error,"V2 low-temperature continuation metadata is invalid");
					}
					const double* below = species.segments[0].coefficients;
					const double* above = species.segments[1].coefficients;
					if( continuationKind == "linear_cp_c1_at_300K_v1" &&
						(below[0] != 0.0 || below[1] != 0.0 || below[4] != 0.0 ||
							below[5] != 0.0 || below[6] != 0.0) ) {
						return Fail(error,"V2 low-temperature continuation is not linear in T");
					}
					const double scale = std::max(CpOverRMagnitude(below,300.0),
						CpOverRMagnitude(above,300.0));
					const double slopeScale = std::max(CpOverRDerivativeMagnitude(below,300.0),
						CpOverRDerivativeMagnitude(above,300.0));
					if( !(std::fabs(CpOverR(below,300.0)-CpOverR(above,300.0)) <=
							1.0e-12*std::max(1.0,scale)) ||
						!(std::fabs(CpOverRDerivative(below,300.0)-CpOverRDerivative(above,300.0)) <=
							1.0e-12*std::max(1.0e-6,slopeScale)) ) {
						return Fail(error,"V2 low-temperature continuation is not C1 at 300 K");
					}
				}
			}
			const FireThermochemistrySegment* reference = FindSegment(species,referenceTemperature);
			if( !reference ) return Fail(error,"methane reference segment is absent");
			const double referenceH = enthalpyScale*CpAntiderivativeOverR(
				reference->coefficients,referenceTemperature)+
				reference->sensibleEnthalpyOffsetJPerKG;
			return (std::isfinite(referenceH) && std::fabs(referenceH) <= 1.0e-8) ||
				Fail(error,"methane h_s(T_ref) is not zero");
		}
	}

	namespace
	{
		// Appendix A §4.1.1: the 13 explicit V2 rows.  Rows 0..10 are exact
		// rationals (fuel, total water with nu_H2O,mass, carrier, eight constituents);
		// rows 11..12 are the binary64 enthalpy bounds, recomputed here from the
		// loaded species at 250 K and 5000 K.
		bool LoadAdmissibilityBoundsV2(
			const RISECBOR64::Value& record,
			const std::vector<std::string>& massState,
			const ExactRational& waterProduct,
			const std::vector<std::string>& speciesOrder,
			const std::vector<FireThermochemistrySpecies>& thermochemistrySpecies,
			const double temperatureMinK,
			const double temperatureMaxK,
			FireAdmissibilityBoundsV2& output,
			std::string* error )
		{
			const std::size_t columns = FireAdmissibilityBoundsV2::ColumnCount;
			const RISECBOR64::Value* bounds = Required(
				record,"admissibility_bounds_v2",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* rows = bounds ? Required(
				*bounds,"rows",RISECBOR64::Value::Array,error) : 0;
			std::vector<std::string> stateOrder;
			std::string comparison;
			double fuelScale = 0.0;
			std::vector<std::string> expectedOrder = massState;
			expectedOrder.push_back("H_s");
			if( !bounds || !rows || bounds->GetMap().size() != 4 ||
				rows->GetArray().size() != FireAdmissibilityBoundsV2::RowCount ||
				massState.size()+1u != columns ||
				!ReadTextArray(*bounds,"state_order",stateOrder,16,error) ||
				stateOrder != expectedOrder ||
				!ReadText(*bounds,"comparison",comparison,error) || comparison != "dot(row,Q)<=0" ||
				!ReadFloat(*bounds,"mass_block_fuel_scale",fuelScale,error) ) {
				return Fail(error,"V2 admissibility bounds header is malformed");
			}
			ExactRational one; one.numerator = ExactSigned(ExactUnsigned(1u));
			ExactRational minusOne = one; minusOne.numerator.negative = true;
			// One correctly rounded nu feeds the row, the scale and the descriptor (§4.1.1).
			const double nu = ExactRationalToNearestBinary64(waterProduct);
			const bool nuAboveOne = !ExactNonnegativeLessOrEqual(waterProduct,one);
			const double expectedFuelScale = nuAboveOne ? nu : 1.0;
			if( waterProduct.numerator.negative || waterProduct.IsZero() || fuelScale != expectedFuelScale ) {
				return Fail(error,"V2 mass-block fuel scale is not max(1, nu_H2O,mass)");
			}
			FireAdmissibilityBoundsV2 result;
			result.stateOrder = stateOrder;
			result.massBlockFuelScale = fuelScale;
			result.coefficients.assign(FireAdmissibilityBoundsV2::RowCount*columns,0.0);
			for( std::size_t row=0; row<FireAdmissibilityBoundsV2::MassRowCount; ++row ) {
				const RISECBOR64::Value& encoded = rows->GetArray()[row];
				std::string name;
				std::vector<ExactRational> exact;
				std::vector<double> numeric;
				std::vector<ExactRational> expected(columns);
				std::string expectedName;
				if( row == 0 ) { expected[0] = minusOne; expectedName = "fuel_nonnegative"; }
				else if( row == 1 ) {
					ExactRational negativeNu = waterProduct;
					negativeNu.numerator.negative = !negativeNu.IsZero();
					expected[0] = negativeNu; expected[1] = minusOne;
					expectedName = "total_water_nonnegative";
				} else if( row == 2 ) {
					expected[0] = one; expected[1] = one;
					for( std::size_t column=2; column+1<columns; ++column ) expected[column] = minusOne;
					expectedName = "carrier_nonnegative";
				} else {
					expected[row-1u] = minusOne;
					expectedName = speciesOrder[row-3u]+"_nonnegative";
				}
				if( encoded.GetType() != RISECBOR64::Value::Map || encoded.GetMap().size() != 2 ||
					!ReadText(encoded,"name",name,error) || name != expectedName ||
					!ReadRationalArray(encoded,"coefficients",exact,numeric,columns,error) ) {
					return Fail(error,"V2 admissibility mass row is malformed");
				}
				for( std::size_t column=0; column<columns; ++column ) {
					if( !ExactRational::Equal(exact[column],expected[column]) ) {
						return Fail(error,"V2 admissibility mass row is not the §4.1.1 row");
					}
					result.coefficients[row*columns+column] =
						ExactRationalToNearestBinary64(exact[column]);
				}
				if( row == 1 && result.coefficients[row*columns] != -nu ) {
					return Fail(error,"V2 admissibility row 1 fuel coefficient is not -nu_H2O,mass");
				}
				result.rowNames.push_back(name);
			}
			const char* enthalpyNames[2] = {"enthalpy_lower", "enthalpy_upper"};
			const double enthalpyTemperatures[2] = {temperatureMinK, temperatureMaxK};
			for( std::size_t bound=0; bound<2; ++bound ) {
				const std::size_t row = FireAdmissibilityBoundsV2::MassRowCount+bound;
				const RISECBOR64::Value& encoded = rows->GetArray()[row];
				const RISECBOR64::Value* values = Required(
					encoded,"coefficients_binary64",RISECBOR64::Value::Array,error);
				std::string name;
				std::vector<double> coefficients;
				if( !values || encoded.GetMap().size() != 2 ||
					!ReadText(encoded,"name",name,error) || name != enthalpyNames[bound] ||
					!ReadFloatArray(*values,coefficients,error) || coefficients.size() != columns ||
					coefficients[0] != 0.0 || coefficients[1] != 0.0 ||
					coefficients[columns-1u] != (bound == 0 ? -1.0 : 1.0) ) {
					return Fail(error,"V2 admissibility enthalpy row is malformed");
				}
				const double sign = bound == 0 ? 1.0 : -1.0;
				const double temperature = enthalpyTemperatures[bound];
				if( thermochemistrySpecies.size()+3u != columns ) {
					return Fail(error,"V2 admissibility bounds species count is invalid");
				}
				for( std::size_t species=0; species<thermochemistrySpecies.size(); ++species ) {
					// The generator selects the first segment whose closed interval holds T.
					const FireThermochemistrySpecies& entry = thermochemistrySpecies[species];
					const FireThermochemistrySegment* segment = 0;
					for( const FireThermochemistrySegment& candidate : entry.segments ) {
						if( candidate.temperatureMinK <= temperature &&
							temperature <= candidate.temperatureMaxK ) { segment = &candidate; break; }
					}
					if( !segment ) return Fail(error,"V2 admissibility bound temperature is outside a species");
					// The generator's expression, term for term and in its order:
					// R/W*(-a0/T + a1 ln T + a2 T + a3 T^2/2 + a4 T^3/3 + a5 T^4/4 + a6 T^5/5) + offset.
					// The powers of 250 and 5000 are exact in binary64, so the row must equal
					// the recomputation bit for bit.
					const double* a = segment->coefficients;
					const double t = temperature, t2 = t*t, t3 = t2*t, t4 = t3*t, t5 = t4*t;
					const double antiderivative = -a[0]/t+a[1]*std::log(t)+a[2]*t+a[3]*t2/2.0+
						a[4]*t3/3.0+a[5]*t4/4.0+a[6]*t5/5.0;
					const double enthalpy = kUniversalGasConstantJPerKMolK/entry.molecularWeightKGPerKMol*
						antiderivative+segment->sensibleEnthalpyOffsetJPerKG;
					if( !std::isfinite(enthalpy) || coefficients[2u+species] != sign*enthalpy ) {
						return Fail(error,"V2 admissibility enthalpy bound does not match h_k(T)");
					}
				}
				for( std::size_t column=0; column<columns; ++column ) {
					result.coefficients[row*columns+column] = coefficients[column];
				}
				result.rowNames.push_back(name);
			}
			output = result;
			return true;
		}
	}

	// ==================================================================
	// FireSimulationMethaneRecord: r51 methane substrate and r60 gate
	// ==================================================================
	FireSimulationMethaneRecord::FireSimulationMethaneRecord() :
		m_valid(false), m_fuelId("methane"), m_temperatureMinK(0.0), m_temperatureMaxK(0.0),
		m_referenceTemperatureK(0.0), m_injectedTemperatureK(300.0), m_pressurePa(0.0),
		m_lowerHeatingValueJPerKG(0.0), m_stoichiometricOxygenKGPerKGFuel(0.0),
		m_sootOxygenKGPerKGCarbon(0.0), m_sootCO2KGPerKGCarbon(0.0),
		m_sootHeatReleaseJPerKGCarbon(0.0), m_pilotTemperatureK(0.0),
		m_autoignitionTemperatureK(0.0), m_sootOxidationTemperatureK(0.0),
		m_sootYieldKGPerKGFuel(0.0),
		m_defaultSootLspPrefactorM3PerKGS(DefaultMethaneSootLspPrefactorM3PerKGS),
		m_defaultSootLtbDiameterNM(DefaultMethaneSootLtbDiameterNM),
		m_defaultRadiativeFraction(0.0),
		m_radiativeFractionMinimum(0.0), m_radiativeFractionMaximum(0.0),
		m_schemaVersion(0u), m_waterProductMassPerFuelMass(0.0),
		m_liquidWaterLatentHeatReferenceJPerKG(0.0),
		m_transportLookupMinK(0.0), m_transportLookupMaxK(0.0),
		m_opacityLookupMinK(0.0), m_opacityLookupMaxK(0.0)
	{
	}

	// Validates header, ignition taxonomy, 7 NASA-9 species, exact-rational
	// element matrix/boundary states/reaction & soot-oxidation balances, physical
	// kernel directions, r60 feasibility envelope, and both §3.7 nullspace proofs.
	// Phase 3 schema_version 2 records take the same path with an eighth species
	// H2O(l) (aerosol_liquid), the (Z_f, Z_w) 10-column mass state, five physical
	// directions, the replayed V2 cp lower bounds, the 13 admissibility rows and the
	// clamped lookup subdomains; V1 records validate exactly as before.
	bool FireSimulationMethaneRecord::LoadSemanticRecord(
		const RISECBOR64::Value& record,
		std::string* error
		)
	{
		const std::vector<std::string> expectedElements = {"C", "H", "O", "N"};
		const RISECBOR64::Value* encodedSchema = record.Find("schema_version");
		const bool isV2 = encodedSchema &&
			encodedSchema->GetType() == RISECBOR64::Value::UnsignedInteger &&
			encodedSchema->GetIntegerArgument() == 2u;
		// V1: 7 constituents and the 8-column [rho*Z, q] mass state.  V2 appends
		// H2O(l) and the water mixture fraction: 8 constituents, 10 mass columns.
		const std::size_t speciesCount = isV2 ? 8u : 7u;
		const std::size_t stateColumns = isV2 ? 10u : 8u;
		const std::size_t speciesColumn = isV2 ? 2u : 1u;
		std::size_t certificateWork = 0u;
		std::string version, kind, status, recordClass, schema, sourceSnapshot;
		if( !ValidateSchemaHeader(record,error,isV2 ? 2u : 1u) ||
			!ReadText(record,"version",version,error) ||
			version != (isV2 ? "2.0.0-preview.1" : "1.0.0-preview.1") ||
			!ReadText(record,"record_kind",kind,error) ||
			(kind != "fire_sim_methane_fuel_closure" && kind != "fire_sim_fuel_closure") ||
			!ReadText(record,"record_name",m_recordName,error) ||
			!ReadText(record,"record_status",status,error) || status != "preview_only" ||
			!ReadText(record,"record_class",recordClass,error) || recordClass != "physical_fuel_preset" ||
			!ReadText(record,"provenance_schema",schema,error) ||
				schema != "fire-optics-canonical-provenance-schema-v1" ||
			!ReadText(record,"source_snapshot_sha256",sourceSnapshot,error) ||
			sourceSnapshot.size() != 64 ||
			!ReadDomain(record,"common_temperature_domain_K",m_temperatureMinK,m_temperatureMaxK,error) ||
			m_temperatureMinK != (isV2 ? 250.0 : 300.0) || m_temperatureMaxK != 5000.0 ||
			!ReadEnvelope(record,"reference_temperature_K",m_referenceTemperatureK,error) ||
			m_referenceTemperatureK != 300.0 ||
			!ReadEnvelope(record,"thermodynamic_pressure_Pa",m_pressurePa,error) ||
			m_pressurePa != 101325.0 ||
			!ReadTextArray(record,"species_order",m_speciesOrder,16,error) ||
			m_speciesOrder.size() != speciesCount ||
			!ReadTextArray(record,"element_order",m_elementOrder,16,error) ||
			m_elementOrder != expectedElements ||
			!ReadBlockers(record,m_predictiveBlockers,error) ) {
			return Fail(error,"fire-simulation fuel record header is invalid");
		}
		const bool isLegacyMethane = (kind == "fire_sim_methane_fuel_closure");
		if( isLegacyMethane ) {
			m_fuelId = "methane";
			if( m_speciesOrder[0] != "CH4" ) {
				return Fail(error,"fire-simulation methane record species_order[0] is not CH4");
			}
		} else {
			if( !ReadText(record,"fuel_id",m_fuelId,error) || m_fuelId.empty() ||
				m_speciesOrder[0].empty() ) {
				return Fail(error,"fire-simulation fuel record is missing fuel_id or fuel species");
			}
		}
		std::vector<std::string> expectedSpecies = {
			m_speciesOrder[0], "O2", "N2", "CO2", "H2O", "CO", "C(gr)"
		};
		if( isV2 ) expectedSpecies.push_back("H2O(l)");
		if( m_speciesOrder != expectedSpecies ) {
			return Fail(error,"fire-simulation fuel record species_order is invalid");
		}
		std::vector<std::string> expectedState = {
			"rho_tot_Z", std::string("q:") + m_speciesOrder[0], "q:O2", "q:N2", "q:CO2", "q:H2O", "q:CO", "q:C(gr)"
		};
		if( isV2 ) {
			expectedState[0] = "rho_tot_Z_f";
			expectedState.insert(expectedState.begin()+1,"rho_tot_Z_w");
			expectedState.push_back("q:H2O(l)");
		}
		const RISECBOR64::Value* constantsSource = Required(
			record,"operational_constants_source",RISECBOR64::Value::Map,error);
		std::string constantsName, constantsDigest;
		double constantsRevision = 0.0;
		if( !constantsSource || constantsSource->GetMap().size() != 3 ||
			!ReadText(*constantsSource,"record_name",constantsName,error) ||
			constantsName.empty() ||
			!ReadText(*constantsSource,"source_file_sha256",constantsDigest,error) ||
			constantsDigest.size() != 64 ||
			!constantsSource->Find("design_revision") ||
			!ReadNumber(*constantsSource->Find("design_revision"),constantsRevision,error) ||
			constantsRevision != 52.0 ||
			(isLegacyMethane && (constantsName != "fire-fuel-methane-v1" ||
				constantsDigest != "be8c6642d306361a6aae36f7d648399f21232dc52490b3db0114a853b37f3307")) ) {
			return Fail(error,"fire-simulation fuel operational-constants authority is invalid");
		}

		auto readOperationalEnvelope = [error](
			const RISECBOR64::Value& envelope,
			const char* expectedUnit,
			const char* expectedUncertainty,
			double& value ) {
			const RISECBOR64::Value* uncertainty = Required(
				envelope,"uncertainty",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* source = Required(
				envelope,"provenance",RISECBOR64::Value::Map,error);
			std::string unit, applicability, kind;
			return uncertainty && source && ReadFloat(envelope,"value",value,error) &&
				ReadText(envelope,"unit",unit,error) && unit == expectedUnit &&
				ReadText(envelope,"applicability",applicability,error) &&
				ValidateUncertainty(*uncertainty,error) &&
				ReadText(*uncertainty,"kind",kind,error) && kind == expectedUncertainty &&
				ValidateProvenance(*source,error);
		};
		const RISECBOR64::Value* ignition = Required(
			record,"ignition_gate",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* pilot = ignition ? Required(
			*ignition,"pilot_temperature_K",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* autoignition = ignition ? Required(
			*ignition,"autoignition_temperature_K",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* pilotUncertainty = pilot ? Required(
			*pilot,"uncertainty",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* pilotBasis = pilot ? Required(
			*pilot,"model_basis",RISECBOR64::Value::Map,error) : 0;
		std::string pilotUnit, pilotApplicability, pilotKind, basisKind;
		if( !ignition || ignition->GetMap().size() != 2 || !pilot || !autoignition ||
			pilot->GetMap().size() != 5 || pilot->Find("provenance") || !pilotUncertainty ||
			!pilotBasis || !ReadFloat(*pilot,"value",m_pilotTemperatureK,error) ||
			!ReadText(*pilot,"unit",pilotUnit,error) || pilotUnit != "K" ||
			!ReadText(*pilot,"applicability",pilotApplicability,error) ||
			!ValidateUncertainty(*pilotUncertainty,error) ||
			!ReadText(*pilotUncertainty,"kind",pilotKind,error) ||
			pilotKind != "design_pinned_exact" ||
			!ReadText(*pilotBasis,"kind",basisKind,error) ||
			basisKind != "design_gate_not_measured_property" ||
			!readOperationalEnvelope(*autoignition,"K","range",
				m_autoignitionTemperatureK) ||
			m_pilotTemperatureK != 600.0 ||
			(isLegacyMethane && m_autoignitionTemperatureK != 810.4) ||
			!(m_pilotTemperatureK < m_autoignitionTemperatureK) ||
			!(m_autoignitionTemperatureK < 1500.0) ) {
			return Fail(error,"fire-simulation fuel ignition taxonomy is invalid");
		}

		const RISECBOR64::Value* encodedSpecies = Required(
			record,"species",RISECBOR64::Value::Array,error);
		const RISECBOR64::Value* formula = Required(
			record,"fuel_formula",RISECBOR64::Value::Map,error);
		if( !encodedSpecies || encodedSpecies->GetArray().size() != expectedSpecies.size() ||
			!formula || formula->GetMap().size() < 2 || formula->GetMap().size() > 3 ) {
			return Fail(error,"fire-simulation fuel species payload is incomplete");
		}
		for( std::size_t index=0; index<expectedSpecies.size(); ++index ) {
			FireThermochemistrySpecies species;
			if( !ReadMethaneThermochemistrySpecies(encodedSpecies->GetArray()[index],
				expectedSpecies[index],m_temperatureMinK,m_temperatureMaxK,
				m_referenceTemperatureK,species,error,isV2 ? 2u : 1u,&certificateWork) ) return false;
			m_thermochemistrySpecies.push_back(species);
		}
		auto readFormulaCount = [error]( const RISECBOR64::Value& encoded, ExactRational& out ) {
			if( encoded.GetType() == RISECBOR64::Value::Map ) {
				return ReadExactRational(encoded,out,error) && !out.numerator.negative;
			}
			double count = 0.0;
			if( !ReadNumber(encoded,count,error) || count < 0.0 || count > 1.0e6 || std::floor(count) != count ) {
				return Fail(error,"fire-simulation fuel formula count is invalid");
			}
			out = ExactRational();
			out.numerator = ExactSigned(ExactUnsigned(static_cast<unsigned int>(count)));
			return true;
		};
		ExactRational fuelC, fuelH, fuelO;
		if( !formula->Find("C") || !formula->Find("H") ||
			!readFormulaCount(*formula->Find("C"),fuelC) || fuelC.IsZero() ||
			!readFormulaCount(*formula->Find("H"),fuelH) || fuelH.IsZero() ) {
			return Fail(error,"fire-simulation fuel formula is invalid");
		}
		if( formula->Find("O") ) {
			if( !readFormulaCount(*formula->Find("O"),fuelO) ) {
				return Fail(error,"fire-simulation fuel formula oxygen count is invalid");
			}
		} else if( formula->GetMap().size() != 2 ) {
			return Fail(error,"fire-simulation fuel formula has unexpected element");
		}
		ExactRational one; one.numerator = ExactSigned(ExactUnsigned(1u));
		ExactRational two; two.numerator = ExactSigned(ExactUnsigned(2u));
		ExactRational four; four.numerator = ExactSigned(ExactUnsigned(4u));
		if( isLegacyMethane && (!ExactRational::Equal(fuelC,one) ||
			!ExactRational::Equal(fuelH,four) || !fuelO.IsZero()) ) {
			return Fail(error,"fire-simulation methane formula is invalid");
		}
		ExactRational negHalfO = ExactRational::Divide(fuelO,two);
		negHalfO.numerator.negative = !negHalfO.IsZero();
		const ExactRational nuO2 = ExactRational::Add(
			ExactRational::Add(fuelC,ExactRational::Divide(fuelH,four)),negHalfO);
		if( nuO2.numerator.negative || nuO2.IsZero() ) {
			return Fail(error,"fire-simulation fuel formula has non-positive stoichiometric oxygen");
		}

		const RISECBOR64::Value* atomicWeights = Required(
			record,"atomic_weights_kg_per_kmol",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* elementMatrixValue = Required(
			record,"element_mass_fraction_matrix",RISECBOR64::Value::Map,error);
		ExactMatrix elementMatrix;
		std::vector<ExactRational> atomic(4);
		const char* atomicNames[] = {"C", "H", "O", "N"};
		if( !atomicWeights || atomicWeights->GetMap().size() != 4 || !elementMatrixValue ||
			!ReadExactMatrix(*elementMatrixValue,elementMatrix,error) ||
			elementMatrix.rows != expectedElements.size() ||
			elementMatrix.columns != expectedSpecies.size() ) {
			return Fail(error,"fire-simulation methane element matrix is malformed");
		}
		for( std::size_t index=0; index<4; ++index ) {
			const RISECBOR64::Value* encoded = atomicWeights->Find(atomicNames[index]);
			if( !encoded || !ReadExactRational(*encoded,atomic[index],error) ||
				atomic[index].numerator.negative || atomic[index].IsZero() ) {
				return Fail(error,"fire-simulation methane atomic weight is invalid");
			}
		}
		const ExactRational zeroCount;
		const ExactRational formulaCounts[7][4] = {
			{fuelC,fuelH,fuelO,zeroCount}, {zeroCount,zeroCount,two,zeroCount},
			{zeroCount,zeroCount,zeroCount,two}, {one,zeroCount,two,zeroCount},
			{zeroCount,two,one,zeroCount}, {one,zeroCount,one,zeroCount},
			{one,zeroCount,zeroCount,zeroCount}
		};
		// The seven core constituents carry exact formula weights; V2's H2O(l)
		// is checked against H2O below.
		const std::size_t coreSpeciesCount = 7u;
		std::vector<ExactRational> exactWeights(coreSpeciesCount);
		std::vector<ExactRational> exactFormationEnthalpies(coreSpeciesCount);
		for( std::size_t speciesIndex=0; speciesIndex<coreSpeciesCount; ++speciesIndex ) {
			ExactRational formulaWeight;
			for( std::size_t element=0; element<4; ++element ) {
				formulaWeight = ExactRational::Add(formulaWeight,
					ExactRational::Multiply(atomic[element],formulaCounts[speciesIndex][element]));
			}
			const RISECBOR64::Value* weightEnvelope = encodedSpecies->GetArray()[speciesIndex].Find(
				"molecular_weight_kg_per_kmol");
			const RISECBOR64::Value* formationEnvelope = encodedSpecies->GetArray()[speciesIndex].Find(
				"formation_enthalpy_J_per_kmol_298p15K");
			if( !weightEnvelope || !weightEnvelope->Find("exact_rational") ||
				!formationEnvelope || !formationEnvelope->Find("exact_rational") ||
				!ReadExactRational(*weightEnvelope->Find("exact_rational"),
					exactWeights[speciesIndex],error) ||
				!ReadExactRational(*formationEnvelope->Find("exact_rational"),
					exactFormationEnthalpies[speciesIndex],error) ||
				exactWeights[speciesIndex].IsZero() ||
				!ExactRational::Equal(formulaWeight,exactWeights[speciesIndex]) ||
				m_thermochemistrySpecies[speciesIndex].molecularWeightKGPerKMol !=
					static_cast<double>(exactWeights[speciesIndex].ToLongDouble()) ||
				m_thermochemistrySpecies[speciesIndex].formationEnthalpyJPerKMol !=
					static_cast<double>(exactFormationEnthalpies[speciesIndex].ToLongDouble()) ) {
				return Fail(error,"methane molecular weight does not match its exact formula");
			}
			for( std::size_t element=0; element<4; ++element ) {
				const ExactRational expectedFraction = ExactRational::Multiply(
					atomic[element],formulaCounts[speciesIndex][element]);
				if( !ExactRational::Equal(expectedFraction,
					ExactRational::Multiply(elementMatrix.At(element,speciesIndex),
						exactWeights[speciesIndex])) ) {
					return Fail(error,"methane element matrix does not derive from formulas and weights");
				}
			}
		}
		m_liquidWaterLatentHeatReferenceJPerKG = 0.0;
		if( isV2 ) {
			// Appendix A §2.1: H2O(l) is aerosol-liquid water sharing H2O's elements
			// and weight, anchored h_s(300 K) = 0 with L_v(300 K) = 2.438 MJ/kg, on
			// [250, 373.15] constant cp_l = 4180 J/(kg K), [373.15, 500] a C1 cubic
			// Hermite bridge, and the pinned CEA H2O vapour cp above 500 K.
			const FireThermochemistrySpecies& vapour = m_thermochemistrySpecies[4];
			const FireThermochemistrySpecies& liquid = m_thermochemistrySpecies[7];
			const RISECBOR64::Value& encodedLiquid = encodedSpecies->GetArray()[7];
			const RISECBOR64::Value* latent = encodedLiquid.Find("latent_heat_reference_J_per_kg");
			double latentReference = 0.0;
			if( !latent || !ReadNumber(*latent,latentReference,error) ||
				latentReference != 2438000.0 ||
				liquid.molecularWeightKGPerKMol != vapour.molecularWeightKGPerKMol ||
				liquid.segments.size() != 4u || vapour.segments.size() != 2u ||
				liquid.segments[0].temperatureMaxK != 373.15 ||
				liquid.segments[1].temperatureMaxK != 500.0 ||
				liquid.segments[2].temperatureMaxK != 1000.0 ||
				vapour.segments[0].temperatureMaxK != 1000.0 ) {
				return Fail(error,"V2 H2O(l) aerosol-liquid record is malformed");
			}
			for( std::size_t row=0; row<elementMatrix.rows; ++row ) {
				if( !ExactRational::Equal(elementMatrix.At(row,7),elementMatrix.At(row,4)) ) {
					return Fail(error,"V2 H2O(l) element column is not H2O's");
				}
			}
			const double cpScale = kUniversalGasConstantJPerKMolK/liquid.molecularWeightKGPerKMol;
			const double* constant = liquid.segments[0].coefficients;
			if( constant[0] != 0.0 || constant[1] != 0.0 || constant[3] != 0.0 ||
				constant[4] != 0.0 || constant[5] != 0.0 || constant[6] != 0.0 ||
				std::fabs(constant[2]*cpScale-4180.0) > 1.0e-9*4180.0 ) {
				return Fail(error,"V2 H2O(l) liquid branch is not the constant cp_l = 4180 J/(kg K)");
			}
			for( std::size_t coefficient=0; coefficient<7; ++coefficient ) {
				if( liquid.segments[2].coefficients[coefficient] !=
						vapour.segments[0].coefficients[coefficient] ||
					liquid.segments[3].coefficients[coefficient] !=
						vapour.segments[1].coefficients[coefficient] ) {
					return Fail(error,"V2 H2O(l) above 500 K is not the pinned H2O vapour cp");
				}
			}
			// The [373.15, 500] K bridge is a cubic Hermite in T (a0 = a1 = a6 = 0) that
			// is C1: cp_l with zero slope at 373.15 K, the vapour cp and slope at 500 K.
			const double* bridge = liquid.segments[1].coefficients;
			if( bridge[0] != 0.0 || bridge[1] != 0.0 || bridge[6] != 0.0 ) {
				return Fail(error,"V2 H2O(l) bridge is not a cubic in T");
			}
			const double joints[2] = {373.15, 500.0};
			for( std::size_t joint=0; joint<2; ++joint ) {
				const double* lowSide = liquid.segments[joint].coefficients;
				const double* highSide = liquid.segments[joint+1].coefficients;
				const double t = joints[joint];
				const double left = CpOverR(lowSide,t);
				const double right = CpOverR(highSide,t);
				const double scale = std::max(CpOverRMagnitude(lowSide,t),CpOverRMagnitude(highSide,t));
				if( !(std::fabs(left-right) <= 1.0e-12*std::max(1.0,scale)) ) {
					return Fail(error,"V2 H2O(l) cp is discontinuous at its bridge");
				}
				const double leftSlope = CpOverRDerivative(lowSide,t);
				const double rightSlope = CpOverRDerivative(highSide,t);
				const double slopeScale = std::max(CpOverRDerivativeMagnitude(lowSide,t),
					CpOverRDerivativeMagnitude(highSide,t));
				if( !(std::fabs(left-right) <= 1.0e-12*std::max(1.0,scale)) ||
					!(std::fabs(leftSlope-rightSlope) <= 1.0e-12*std::max(1.0e-6,slopeScale)) ) {
					return Fail(error,"V2 H2O(l) cp slope is discontinuous at its bridge");
				}
			}
			if( !(std::fabs(CpOverRDerivative(bridge,373.15)) <=
				1.0e-12*std::max(1.0e-6,CpOverRDerivativeMagnitude(bridge,373.15))) ) {
				return Fail(error,"V2 H2O(l) bridge slope at 373.15 K is not zero");
			}
			// Formation enthalpy: H2O's less the latent heat at 298.15 K, carried
			// from L_v(300 K) by the vapour and liquid sensible enthalpies.
			const FireThermochemistrySegment* vapourSegment = FindSegment(vapour,298.15);
			if( !vapourSegment ) return Fail(error,"V2 H2O vapour does not cover 298.15 K");
			const double vapourH298 = kUniversalGasConstantJPerKMolK/vapour.molecularWeightKGPerKMol*
				CpAntiderivativeOverR(vapourSegment->coefficients,298.15)+
				vapourSegment->sensibleEnthalpyOffsetJPerKG;
			const double latent298 = latentReference+vapourH298-4180.0*(298.15-300.0);
			const double expectedFormation = vapour.formationEnthalpyJPerKMol-
				latent298*vapour.molecularWeightKGPerKMol;
			if( !(std::fabs(liquid.formationEnthalpyJPerKMol-expectedFormation) <=
				1.0e-9*std::fabs(expectedFormation)) ) {
				return Fail(error,"V2 H2O(l) formation enthalpy does not carry the latent heat");
			}
			m_liquidWaterLatentHeatReferenceJPerKG = latentReference;
		}
		m_elementMassFractionMatrix.clear();
		for( const ExactRational& value : elementMatrix.entries ) {
			m_elementMassFractionMatrix.push_back(static_cast<double>(value.ToLongDouble()));
		}

		const RISECBOR64::Value* ambient = Required(
			record,"ambient_state",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* injected = Required(
			record,"injected_fuel_state",RISECBOR64::Value::Map,error);
		std::vector<ExactRational> ambientMass, injectedMass, ambientElements, injectedElements;
		std::vector<double> ignored;
		double ambientTemperature = 0.0, injectedTemperature = 0.0;
		if( !ambient || !injected ||
			!ReadEnvelope(*ambient,"temperature_K",ambientTemperature,error) ||
			!ReadEnvelope(*injected,"temperature_K",injectedTemperature,error) ||
			ambientTemperature != m_referenceTemperatureK ||
			(isLegacyMethane ? (injectedTemperature != m_referenceTemperatureK) :
				!(injectedTemperature >= m_referenceTemperatureK &&
					injectedTemperature < m_autoignitionTemperatureK &&
					injectedTemperature <= m_temperatureMaxK)) ||
			!ReadRationalArray(*ambient,"mass_fractions",ambientMass,m_ambientMassFractions,speciesCount,error) ||
			!ReadRationalArray(*injected,"mass_fractions",injectedMass,m_injectedMassFractions,speciesCount,error) ||
			!ReadRationalArray(*ambient,"element_mass_fractions",ambientElements,ignored,4,error) ||
			!ReadRationalArray(*injected,"element_mass_fractions",injectedElements,ignored,4,error) ) {
			return Fail(error,"fire-simulation methane boundary states are malformed");
		}
		m_injectedTemperatureK = injectedTemperature;
		ExactRational massSum, injectionSum;
		for( std::size_t column=0; column<speciesCount; ++column ) {
			massSum = ExactRational::Add(massSum,ambientMass[column]);
			injectionSum = ExactRational::Add(injectionSum,injectedMass[column]);
		}
		if( !ExactRational::Equal(massSum,one) || !ExactRational::Equal(injectionSum,one) ||
			!ExactRational::Equal(injectedMass[0],one) ) {
			return Fail(error,"fire-simulation methane boundary mass fractions do not sum exactly");
		}
		for( std::size_t column=1; column<speciesCount; ++column ) {
			if( !injectedMass[column].IsZero() ) return Fail(error,"methane injection is not pure CH4");
		}
		// V2 retains the dry-air embedded ambient (Appendix A §4.1.1): no condensed water.
		if( isV2 && !ambientMass[7].IsZero() ) {
			return Fail(error,"V2 embedded ambient state is not dry");
		}
		for( std::size_t row=0; row<4; ++row ) {
			ExactRational ambientValue, injectedValue;
			for( std::size_t column=0; column<speciesCount; ++column ) {
				ambientValue = ExactRational::Add(ambientValue,ExactRational::Multiply(
					elementMatrix.At(row,column),ambientMass[column]));
				injectedValue = ExactRational::Add(injectedValue,ExactRational::Multiply(
					elementMatrix.At(row,column),injectedMass[column]));
			}
			if( !ExactRational::Equal(ambientValue,ambientElements[row]) ||
				!ExactRational::Equal(injectedValue,injectedElements[row]) ) {
				return Fail(error,"fire-simulation methane boundary element arithmetic is false");
			}
		}
		const RISECBOR64::Value* sootYieldEnvelope = Required(
			record,"gross_soot_yield_kg_per_kg_fuel",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* radiativeEnvelope = Required(
			record,"radiative_fraction_default",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* radiativeUncertainty = radiativeEnvelope ? Required(
			*radiativeEnvelope,"uncertainty",RISECBOR64::Value::Map,error) : 0;
		std::vector<double> radiativeRange;
		std::string overridePolicy;
		const bool sootYieldOk = sootYieldEnvelope &&
			(readOperationalEnvelope(*sootYieldEnvelope,"kg soot / kg fuel",
				isLegacyMethane ? "measured_1sigma" : "range",m_sootYieldKGPerKGFuel) ||
			 (!isLegacyMethane && readOperationalEnvelope(*sootYieldEnvelope,"kg soot / kg fuel",
				"measured_1sigma",m_sootYieldKGPerKGFuel)));
		if( !sootYieldOk || !radiativeEnvelope || !radiativeUncertainty ||
			(isLegacyMethane && m_sootYieldKGPerKGFuel != 0.0) ||
			m_sootYieldKGPerKGFuel < 0.0 || m_sootYieldKGPerKGFuel > 0.5 ||
			!readOperationalEnvelope(*radiativeEnvelope,"dimensionless","range",
				m_defaultRadiativeFraction) ||
			!ReadText(*radiativeEnvelope,"override_policy",overridePolicy,error) ||
			overridePolicy != "case_record_whole_record_override_with_case_record_id" ||
			!radiativeUncertainty->Find("magnitude") ||
			!ReadFloatArray(*radiativeUncertainty->Find("magnitude"),radiativeRange,error) ||
			radiativeRange.size() != 2 ||
			!(radiativeRange[0] > 0.0 && radiativeRange[0] <= m_defaultRadiativeFraction &&
				m_defaultRadiativeFraction <= radiativeRange[1] && radiativeRange[1] <= 1.0) ||
			(isLegacyMethane && (radiativeRange[0] != 0.07 || radiativeRange[1] != 0.28 ||
				m_defaultRadiativeFraction != 0.2)) ) {
			return Fail(error,"fire-simulation fuel soot/radiative taxonomy is invalid");
		}
		m_radiativeFractionMinimum = radiativeRange[0];
		m_radiativeFractionMaximum = radiativeRange[1];
		const RISECBOR64::Value* densityReference = Required(
			record,"soot_density_reference",RISECBOR64::Value::Map,error);
		std::string densityComponent, densityField, densityConversion;
		if( !densityReference || densityReference->GetMap().size() != 5 ||
			densityReference->Find("value") ||
			!ReadText(*densityReference,"optics_preset_record_name",
				m_sootDensityOpticsRecordName,error) ||
			m_sootDensityOpticsRecordName != "fire-optics-predictive-v1" ||
			!ReadText(*densityReference,"optics_preset_record_id",
				m_sootDensityOpticsRecordId,error) ||
			m_sootDensityOpticsRecordId !=
				"2cdd00456431fd0c020ee8e28b01bc59e92586beb6ac8f6ea77efa31276ad137" ||
			!ReadText(*densityReference,"component_record_name",densityComponent,error) ||
			densityComponent != "soot-mac-equivalent-e-v1" ||
			!ReadText(*densityReference,"field_path",densityField,error) ||
			densityField != "effective_absorption.pinned_density_g_cm3" ||
			!ReadText(*densityReference,"conversion",densityConversion,error) ||
			densityConversion != "kg_per_m3=1000*g_per_cm3" ) {
			return Fail(error,"fire-simulation methane soot density is not an adopted optics reference");
		}

		const RISECBOR64::Value* heating = Required(
			record,"lower_heating_value_J_per_kg",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* reaction = Required(
			record,"primary_reaction",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* condensable = Required(
			record,"condensable_stream",RISECBOR64::Value::Map,error);
		ExactRational exactHeating, oxygen, reactionEnthalpy, effectiveOxygen, effectiveHeat;
		ExactRational sootYield, condensableYield;
		std::vector<ExactRational> reactionDelta;
		std::string derivation, equation, condensableKind;
		const RISECBOR64::Value* exactHeatingValue = heating ? Required(
			*heating,"exact_rational",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* oxygenValue = reaction ? Required(
			*reaction,"stoichiometric_oxygen_kg_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* reactionEnthalpyValue = reaction ? Required(
			*reaction,"reaction_enthalpy_J_per_kmol",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* productCoefficients = reaction ? Required(
			*reaction,"product_coefficients_kg_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* effectiveOxygenValue = reaction ? Required(
			*reaction,"effective_stoichiometric_oxygen_kg_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* effectiveHeatValue = reaction ? Required(
			*reaction,"effective_heat_release_J_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* sootYieldValue = reaction ? Required(
			*reaction,"gross_soot_yield_kg_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* condensableYieldValue = reaction ? Required(
			*reaction,"condensable_yield_kg_per_kg_fuel",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* heatingProvenance = heating ? Required(
			*heating,"provenance",RISECBOR64::Value::Map,error) : 0;
		if( !heating || !reaction || !condensable || !exactHeatingValue || !oxygenValue ||
			!reactionEnthalpyValue || !effectiveOxygenValue || !effectiveHeatValue ||
			!productCoefficients || productCoefficients->GetMap().size() != 4 ||
			!sootYieldValue || !condensableYieldValue || !heatingProvenance ||
			!ReadFloat(*heating,"value",m_lowerHeatingValueJPerKG,error) ||
			!ReadText(*heating,"derivation",derivation,error) ||
			!ValidateProvenance(*heatingProvenance,error) ||
			!ReadExactRational(*exactHeatingValue,exactHeating,error) ||
			!ReadText(*reaction,"equation",equation,error) ||
			(isLegacyMethane ? (equation != "CH4+2O2->CO2+2H2O") : equation.empty()) ||
			!ReadExactRational(*oxygenValue,oxygen,error) || oxygen.numerator.negative || oxygen.IsZero() ||
			!ReadExactRational(*reactionEnthalpyValue,reactionEnthalpy,error) ||
				!reactionEnthalpy.numerator.negative || reactionEnthalpy.IsZero() ||
			!ReadExactRational(*effectiveOxygenValue,effectiveOxygen,error) ||
			!ReadExactRational(*effectiveHeatValue,effectiveHeat,error) ||
			!ReadExactRational(*sootYieldValue,sootYield,error) || !sootYield.IsZero() ||
			(isLegacyMethane && static_cast<double>(sootYield.ToLongDouble()) != m_sootYieldKGPerKGFuel) ||
			!ReadExactRational(*condensableYieldValue,condensableYield,error) || !condensableYield.IsZero() ||
			!ReadRationalArray(*reaction,"constituent_delta_kg_per_kg_fuel",reactionDelta,
				m_primaryReactionDelta,speciesCount,error) ||
			!ReadText(*condensable,"kind",condensableKind,error) || condensableKind != "none" ||
			!ExactRational::Equal(exactHeating,effectiveHeat) ||
			!ExactRational::Equal(oxygen,effectiveOxygen) ||
			m_lowerHeatingValueJPerKG != static_cast<double>(exactHeating.ToLongDouble()) ) {
			return Fail(error,"fire-simulation fuel reaction closure is malformed");
		}
		const ExactRational nuCO2 = fuelC;
		const ExactRational nuH2O = ExactRational::Divide(fuelH,two);
		ExactRational expectedReactionEnthalpy = ExactRational::Add(
			ExactRational::Multiply(nuCO2,exactFormationEnthalpies[3]),
			ExactRational::Multiply(nuH2O,exactFormationEnthalpies[4]));
		ExactRational negativeFuelFormation = exactFormationEnthalpies[0];
		negativeFuelFormation.numerator.negative = !negativeFuelFormation.IsZero() &&
			!negativeFuelFormation.numerator.negative;
		expectedReactionEnthalpy = ExactRational::Add(
			expectedReactionEnthalpy,negativeFuelFormation);
		ExactRational releasedHeat = expectedReactionEnthalpy;
		releasedHeat.numerator.negative = !releasedHeat.IsZero() &&
			!releasedHeat.numerator.negative;
		const ExactRational expectedHeating = ExactRational::Divide(
			releasedHeat,exactWeights[0]);
		const ExactRational expectedOxygen = ExactRational::Divide(
			ExactRational::Multiply(nuO2,exactWeights[1]),exactWeights[0]);
		const ExactRational expectedCO2 = ExactRational::Divide(
			ExactRational::Multiply(nuCO2,exactWeights[3]),exactWeights[0]);
		const ExactRational expectedH2O = ExactRational::Divide(
			ExactRational::Multiply(nuH2O,exactWeights[4]),exactWeights[0]);
		ExactRational productCO2, productH2O, productCO, productCarbon;
		if( !productCoefficients->Find("CO2") || !productCoefficients->Find("H2O") ||
			!productCoefficients->Find("CO") || !productCoefficients->Find("C(gr)") ||
			!ReadExactRational(*productCoefficients->Find("CO2"),productCO2,error) ||
			!ReadExactRational(*productCoefficients->Find("H2O"),productH2O,error) ||
			!ReadExactRational(*productCoefficients->Find("CO"),productCO,error) ||
			!ReadExactRational(*productCoefficients->Find("C(gr)"),productCarbon,error) ||
			!ExactRational::Equal(reactionEnthalpy,expectedReactionEnthalpy) ||
			!ExactRational::Equal(exactHeating,expectedHeating) ||
			!ExactRational::Equal(oxygen,expectedOxygen) ||
			!ExactRational::Equal(productCO2,expectedCO2) ||
			!ExactRational::Equal(productH2O,expectedH2O) ||
			!productCO.IsZero() || !productCarbon.IsZero() ) {
			return Fail(error,"methane LHV and products do not derive from its species record");
		}
		m_stoichiometricOxygenKGPerKGFuel = static_cast<double>(oxygen.ToLongDouble());
		ExactRational reactionMass;
		for( const ExactRational& value : reactionDelta ) reactionMass = ExactRational::Add(reactionMass,value);
		ExactRational minusOne = one; minusOne.numerator.negative = true;
		if( !reactionMass.IsZero() || !ExactRational::Equal(reactionDelta[0],minusOne) ) {
			return Fail(error,"fire-simulation methane primary reaction mass balance is false");
		}
		// V2's eighth entry (H2O(l)) is zero: combustion water is vapour.
		std::vector<ExactRational> expectedDelta = {
			minusOne, ExactRational::Multiply(minusOne,expectedOxygen), ExactRational(),
			expectedCO2, expectedH2O, ExactRational(), ExactRational()
		};
		expectedDelta.resize(speciesCount);
		for( std::size_t index=0; index<speciesCount; ++index ) {
			if( !ExactRational::Equal(reactionDelta[index],expectedDelta[index]) ) {
				return Fail(error,"methane reaction delta does not match its derived products");
			}
		}
		m_waterProductMassPerFuelMass = ExactRationalToNearestBinary64(productH2O);
		for( std::size_t row=0; row<4; ++row ) {
			ExactRational residual;
			for( std::size_t column=0; column<speciesCount; ++column ) residual = ExactRational::Add(
				residual,ExactRational::Multiply(elementMatrix.At(row,column),reactionDelta[column]));
			if( !residual.IsZero() ) return Fail(error,"fire-simulation methane element balance is false");
		}
		const RISECBOR64::Value* sootOxidation = Required(
			record,"soot_oxidation",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* oxidationTemperature = sootOxidation ? Required(
			*sootOxidation,"activation_temperature_K",RISECBOR64::Value::Map,error) : 0;
		ExactRational sootOxygen, sootCO2, sootHeat, sootMassResidual;
		std::string sootEquation;
		if( !sootOxidation || !oxidationTemperature ||
			!readOperationalEnvelope(*oxidationTemperature,"K","assumption_bound",
				m_sootOxidationTemperatureK) || m_sootOxidationTemperatureK != 1300.0 ||
			!ReadText(*sootOxidation,"equation",sootEquation,error) || sootEquation != "C(gr)+O2->CO2" ||
			!sootOxidation->Find("oxygen_kg_per_kg_carbon") ||
			!ReadExactRational(*sootOxidation->Find("oxygen_kg_per_kg_carbon"),sootOxygen,error) ||
			!sootOxidation->Find("co2_kg_per_kg_carbon") ||
			!ReadExactRational(*sootOxidation->Find("co2_kg_per_kg_carbon"),sootCO2,error) ||
			!sootOxidation->Find("heat_release_J_per_kg_carbon") ||
			!ReadExactRational(*sootOxidation->Find("heat_release_J_per_kg_carbon"),sootHeat,error) ||
			!sootOxidation->Find("exact_mass_residual") ||
			!ReadExactRational(*sootOxidation->Find("exact_mass_residual"),sootMassResidual,error) ||
			!sootMassResidual.IsZero() || sootOxygen.numerator.negative || sootCO2.numerator.negative ||
			sootHeat.numerator.negative || sootOxygen.IsZero() || sootCO2.IsZero() || sootHeat.IsZero() ) {
			return Fail(error,"fire-simulation methane soot oxidation closure is malformed");
		}
		ExactRational sootMass = ExactRational::Add(one,sootOxygen);
		const ExactRational expectedSootOxygen = ExactRational::Divide(
			exactWeights[1],exactWeights[6]);
		const ExactRational expectedSootCO2 = ExactRational::Divide(
			exactWeights[3],exactWeights[6]);
		ExactRational expectedSootReaction = ExactRational::Add(
			exactFormationEnthalpies[3],ExactRational::Multiply(
				minusOne,exactFormationEnthalpies[6]));
		expectedSootReaction = ExactRational::Add(expectedSootReaction,
			ExactRational::Multiply(minusOne,exactFormationEnthalpies[1]));
		expectedSootReaction.numerator.negative = !expectedSootReaction.IsZero() &&
			!expectedSootReaction.numerator.negative;
		const ExactRational expectedSootHeat = ExactRational::Divide(
			expectedSootReaction,exactWeights[6]);
		if( !ExactRational::Equal(sootMass,sootCO2) ||
			!ExactRational::Equal(sootOxygen,expectedSootOxygen) ||
			!ExactRational::Equal(sootCO2,expectedSootCO2) ||
			!ExactRational::Equal(sootHeat,expectedSootHeat) ) {
			return Fail(error,"fire-simulation methane soot oxidation mass balance is false");
		}
		m_sootOxygenKGPerKGCarbon = static_cast<double>(sootOxygen.ToLongDouble());
		m_sootCO2KGPerKGCarbon = static_cast<double>(sootCO2.ToLongDouble());
		m_sootHeatReleaseJPerKGCarbon = static_cast<double>(sootHeat.ToLongDouble());
		if( !(m_sootHeatReleaseJPerKGCarbon > 0.0) ||
			!std::isfinite(SootLspFormationHeatJPerKGCarbon()) ||
			!(SootLspFormationHeatJPerKGCarbon() >= 0.0) ) {
			return Fail(error,"fire-simulation fuel record fails non-negative O2-free soot formation heat guard");
		}
		m_defaultSootLspPrefactorM3PerKGS = DefaultMethaneSootLspPrefactorM3PerKGS;
		m_defaultSootLtbDiameterNM = DefaultMethaneSootLtbDiameterNM;
		if( const RISECBOR64::Value* lspDefaults = record.Find("soot_lsp_defaults") ) {
			double prefactor = 0.0, diameterNM = 0.0;
			if( lspDefaults->GetType() != RISECBOR64::Value::Map ||
				!ReadFloat(*lspDefaults,"default_prefactor_m3_per_kg_s",prefactor,error) ||
				!(prefactor > 0.0 && prefactor <= 1000.0) ||
				!ReadFloat(*lspDefaults,"default_ltb_diameter_nm",diameterNM,error) ||
				!(diameterNM >= 5.0 && diameterNM <= 100.0) ) {
				return Fail(error,"fire-simulation fuel soot_lsp_defaults are invalid");
			}
			m_defaultSootLspPrefactorM3PerKGS = prefactor;
			m_defaultSootLtbDiameterNM = diameterNM;
		}

		const RISECBOR64::Value* physicalKernel = Required(
			record,"physical_kernel_consistency",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* atomicSource = physicalKernel ? Required(
			*physicalKernel,"atomic_weight_source",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* sourceWeights = atomicSource ? Required(
			*atomicSource,"values_kg_per_kmol",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* symbolic = physicalKernel ? Required(
			*physicalKernel,"symbolic_derived_constraints",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* directions = physicalKernel ? Required(
			*physicalKernel,"physical_directions",RISECBOR64::Value::Array,error) : 0;
		std::string physicalVersion, atomicKind, atomicSnapshot;
		std::string omittedRow, massConstraint, affineConstraint;
		std::vector<std::string> storedRows;
		if( !physicalKernel || physicalKernel->GetMap().size() != 5 || !atomicSource ||
			atomicSource->GetMap().size() != 3 || !sourceWeights || !symbolic ||
			symbolic->GetMap().size() != 3 || !directions ||
			directions->GetArray().size() != (isV2 ? 5u : 3u) ||
			!ReadText(*physicalKernel,"certificate_version",physicalVersion,error) ||
			physicalVersion != (isV2 ? "physical_kernel_consistency_v2" :
				"physical_kernel_consistency_v1") ||
			!ReadText(*atomicSource,"kind",atomicKind,error) ||
			atomicKind != "pinned_nasa_formula_weight_exact_rational_v1" ||
			!ReadText(*atomicSource,"source_snapshot_sha256",atomicSnapshot,error) ||
			atomicSnapshot != sourceSnapshot ||
			!ReadTextArray(*physicalKernel,"stored_independent_constraint_rows",storedRows,4,error) ||
			storedRows != std::vector<std::string>({"C","H","O"}) ||
			!ReadText(*symbolic,"omitted_element_row",omittedRow,error) ||
			omittedRow != "N=-(C+H+O)" ||
			!ReadText(*symbolic,"mass",massConstraint,error) ||
			massConstraint != "sum_element_mass_fractions=1" ||
			!ReadText(*symbolic,"b_of_Z",affineConstraint,error) ||
			affineConstraint != (isV2 ? "b=b_air+Z_f*(b_fuel-b_air)+Z_w*(b_water-b_air)" :
				"b(Z)=b_ambient+Z*(b_injected-b_ambient)") ) {
			return Fail(error,"fire-simulation physical-kernel certificate header is malformed");
		}
		for( std::size_t element=0; element<4; ++element ) {
			const RISECBOR64::Value* encodedWeight = sourceWeights->Find(atomicNames[element]);
			ExactRational sourceWeight;
			if( !encodedWeight || !ReadExactRational(*encodedWeight,sourceWeight,error) ||
				!ExactRational::Equal(sourceWeight,atomic[element]) ) {
				return Fail(error,"fire-simulation physical kernel uses a second atomic-weight source");
			}
		}

		ExactMatrix exactFullA;
		exactFullA.rows = 4; exactFullA.columns = stateColumns;
		for( std::size_t row=0; row<4; ++row ) {
			ExactRational injectedMinusAmbient = ExactRational::Add(injectedElements[row],
				ExactRational::Multiply(minusOne,ambientElements[row]));
			injectedMinusAmbient.numerator.negative = !injectedMinusAmbient.IsZero() &&
				!injectedMinusAmbient.numerator.negative;
			exactFullA.entries.push_back(injectedMinusAmbient);
			if( isV2 ) {
				// Z_w column: -(b_water - b_air), b_water the H2O element column.
				ExactRational waterMinusAmbient = ExactRational::Add(elementMatrix.At(row,4),
					ExactRational::Multiply(minusOne,ambientElements[row]));
				waterMinusAmbient.numerator.negative = !waterMinusAmbient.IsZero() &&
					!waterMinusAmbient.numerator.negative;
				exactFullA.entries.push_back(waterMinusAmbient);
			}
			for( std::size_t column=0; column<speciesCount; ++column ) {
				exactFullA.entries.push_back(ExactRational::Add(elementMatrix.At(row,column),
					ExactRational::Multiply(minusOne,ambientElements[row])));
			}
		}
		const char* directionNames[] = {
			"injected_minus_ambient_stream", "primary_combustion",
			"withheld_soot_complete_oxidation", "water_minus_ambient_stream",
			"water_condensation"
		};
		for( std::size_t directionIndex=0; directionIndex<(isV2 ? 5u : 3u); ++directionIndex ) {
			const RISECBOR64::Value& direction = directions->GetArray()[directionIndex];
			std::string directionName;
			std::vector<ExactRational> stateDelta, encodedResidual;
			std::vector<double> numericDirection, ignoredResidual;
			if( direction.GetType() != RISECBOR64::Value::Map || direction.GetMap().size() != 3 ||
				!ReadText(direction,"name",directionName,error) ||
				directionName != directionNames[directionIndex] ||
				!ReadRationalArray(direction,"state_delta",stateDelta,numericDirection,stateColumns,error) ||
				!ReadRationalArray(direction,"exact_A_Q_residual",encodedResidual,
					ignoredResidual,4,error) ) {
				return Fail(error,"fire-simulation physical direction certificate is malformed");
			}
			// Columns: V1 [rho*Z, q(7)]; V2 [rho*Z_f, rho*Z_w, q(8)].
			std::vector<ExactRational> expectedDirection(stateColumns);
			const std::size_t q = speciesColumn;
			if( directionIndex == 0 ) {
				expectedDirection[0] = one;
				for( std::size_t column=0; column<speciesCount; ++column ) expectedDirection[column+q] =
					ExactRational::Add(injectedMass[column],
						ExactRational::Multiply(minusOne,ambientMass[column]));
			} else if( directionIndex == 1 ) {
				for( std::size_t column=0; column<speciesCount; ++column )
					expectedDirection[column+q] = reactionDelta[column];
			} else if( directionIndex == 2 ) {
				expectedDirection[q+1] = ExactRational::Multiply(minusOne,sootOxygen);
				expectedDirection[q+3] = sootCO2;
				expectedDirection[q+6] = minusOne;
			} else if( directionIndex == 3 ) {
				// V2 humid stream along (0, Z_w): pure H2O minus the dry ambient.
				expectedDirection[1] = one;
				for( std::size_t column=0; column<speciesCount; ++column ) expectedDirection[column+q] =
					ExactRational::Add(column == 4 ? one : ExactRational(),
						ExactRational::Multiply(minusOne,ambientMass[column]));
			} else {
				// V2 saturation adjustment: H2O -> H2O(l) at fixed elements.
				expectedDirection[q+4] = minusOne;
				expectedDirection[q+7] = one;
			}
			for( std::size_t entry=0; entry<stateColumns; ++entry ) {
				if( !ExactRational::Equal(stateDelta[entry],expectedDirection[entry]) ) {
					return Fail(error,"fire-simulation physical direction is not record-derived");
				}
			}
			if( directionIndex == 2 ) {
				m_sootOxidationDelta.assign(numericDirection.begin()+
					static_cast<std::ptrdiff_t>(q),numericDirection.end());
			}
			ExactMatrix deltaMatrix, residualMatrix;
			deltaMatrix.rows = stateColumns; deltaMatrix.columns = 1; deltaMatrix.entries = stateDelta;
			if( !ExactMatrixMultiply(exactFullA,deltaMatrix,residualMatrix) ||
				!ExactMatrixIsZero(residualMatrix) ) {
				return Fail(error,"fire-simulation physical direction fails exact A_Q identity");
			}
			for( const ExactRational& residual : encodedResidual ) {
				if( !residual.IsZero() ) return Fail(error,
					"fire-simulation claimed physical direction residual is nonzero");
			}
		}

		// The r60 accepted-state feasibility envelope is a V1 certificate; the V2
		// generator removes it (V2 states use the §4.1.1 13-row scales instead).
		if( isV2 && record.Find("accepted_state_feasibility_envelope") ) {
			return Fail(error,"V2 fuel record carries the V1 accepted-state feasibility envelope");
		}
		if( !isV2 ) {
		const RISECBOR64::Value* feasibility = Required(
			record,"accepted_state_feasibility_envelope",RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* producerBounds = feasibility ? Required(
			*feasibility,"producer_bounds",RISECBOR64::Value::Map,error) : 0;
		const RISECBOR64::Value* producerDerivations = feasibility ? Required(
			*feasibility,"producer_bound_derivations",RISECBOR64::Value::Map,error) : 0;
		std::string feasibilityVersion, scaleRule, massScale, energyScale, kappaDerivation;
		std::string limiterProof, rowProof, projectionProof, sourceProof, ledgerProof;
		FireAcceptedStateFeasibilityEnvelope envelope;
		if( !feasibility || feasibility->GetMap().size() != 9 || !producerBounds ||
			producerBounds->GetMap().size() != 5 || !producerDerivations ||
			producerDerivations->GetMap().size() != 5 ||
			!ReadText(*feasibility,"certificate_version",feasibilityVersion,error) ||
			feasibilityVersion != "accepted_state_feasibility_envelope_v1" ||
			!ReadText(*feasibility,"scale_rule",scaleRule,error) ||
			scaleRule != "scale_r=max(1,accumulation_bound_for_row_r)" ||
			!ReadText(*feasibility,"mass_block_scale",massScale,error) ||
			massScale != "max(1,abs(rhoZ)+sum_j(abs(q_j)))" ||
			!ReadText(*feasibility,"energy_block_scale",energyScale,error) ||
			energyScale != "max(1,abs(Hs)+sum_j(abs(h_lo_j*q_j))+sum_j(abs(h_hi_j*q_j)))" ||
			!ReadText(*feasibility,"kappa_derivation",kappaDerivation,error) ||
			kappaDerivation != "next_power_of_two(2384)=4096" ||
			!ReadText(*producerDerivations,"limiter",limiterProof,error) ||
			limiterProof != "pinned_outward_reserve=1024" ||
			!ReadText(*producerDerivations,"row_accumulation",rowProof,error) ||
			rowProof != "open3d_worst_path_units=48;gamma_48_over_epsilon<49<64" ||
			!ReadText(*producerDerivations,"nullspace_projection",projectionProof,error) ||
			projectionProof != "projector_certificate_1024+two_matvec_rounding_lt16=1040" ||
			!ReadText(*producerDerivations,"source_packet",sourceProof,error) ||
			sourceProof != "fixed_leaf_and_packet_expression_units<=127<128" ||
			!ReadText(*producerDerivations,"ledger_reduction",ledgerProof,error) ||
			ledgerProof != "fixed_pairwise_tree_and_leaf_units<=127<128" ||
			!ReadFloat(*producerBounds,"limiter_outward_factor_epsilon64",
				envelope.limiterOutwardFactorEpsilon64,error) ||
			!ReadFloat(*producerBounds,"row_accumulation_factor_epsilon64",
				envelope.rowAccumulationFactorEpsilon64,error) ||
			!ReadFloat(*producerBounds,"nullspace_projection_factor_epsilon64",
				envelope.nullspaceProjectionFactorEpsilon64,error) ||
			!ReadFloat(*producerBounds,"source_packet_factor_epsilon64",
				envelope.sourcePacketFactorEpsilon64,error) ||
			!ReadFloat(*producerBounds,"ledger_reduction_factor_epsilon64",
				envelope.ledgerReductionFactorEpsilon64,error) ||
			!ReadFloat(*feasibility,"derived_union_factor_epsilon64",
				envelope.derivedUnionFactorEpsilon64,error) ||
			!ReadFloat(*feasibility,"kappa_epsilon64",envelope.kappaEpsilon64,error) ||
			envelope.limiterOutwardFactorEpsilon64 != 1024.0 ||
			envelope.rowAccumulationFactorEpsilon64 != 64.0 ||
			envelope.nullspaceProjectionFactorEpsilon64 != 1040.0 ||
			envelope.sourcePacketFactorEpsilon64 != 128.0 ||
			envelope.ledgerReductionFactorEpsilon64 != 128.0 ||
			envelope.derivedUnionFactorEpsilon64 !=
				envelope.limiterOutwardFactorEpsilon64+
				envelope.rowAccumulationFactorEpsilon64+
				envelope.nullspaceProjectionFactorEpsilon64+
				envelope.sourcePacketFactorEpsilon64+
				envelope.ledgerReductionFactorEpsilon64 ||
			envelope.derivedUnionFactorEpsilon64 != 2384.0 ||
			envelope.kappaEpsilon64 != 4096.0 ||
			envelope.kappaEpsilon64 < envelope.derivedUnionFactorEpsilon64 ||
			envelope.kappaEpsilon64 >= 2.0*envelope.derivedUnionFactorEpsilon64 ) {
			return Fail(error,"fire-simulation accepted-state feasibility certificate is malformed");
		}
		// Precision-class extension of the immutable v1 record.  The embedded
		// r60 certificate and golden-checkpoint identity remain byte-identical.
		// Remap contributes 256 eps32, the r96 composed force certificate 64
		// eps32 (and subsumes r93's 8-ULP kernel result), each of the two
		// resident projections contributes 256 eps32, and the frozen source
		// packet expression plus represented add contributes 128 eps32.  The
		// union is 960; r60's existing next-power-of-two construction therefore
		// still selects kappa32=1024.
		envelope.remapFactorEpsilon32=256.0;
		envelope.composedForceFactorEpsilon32=64.0;
		envelope.projectionFactorEpsilon32=256.0;
		envelope.sourcePacketFactorEpsilon32=128.0;
		envelope.derivedUnionFactorEpsilon32=
			envelope.remapFactorEpsilon32+envelope.composedForceFactorEpsilon32+
			2.0*envelope.projectionFactorEpsilon32+envelope.sourcePacketFactorEpsilon32;
		envelope.kappaEpsilon32=1024.0;
		if(envelope.derivedUnionFactorEpsilon32!=960.0||
			envelope.kappaEpsilon32<envelope.derivedUnionFactorEpsilon32||
			envelope.kappaEpsilon32>=2.0*envelope.derivedUnionFactorEpsilon32)
			return Fail(error,"fire-simulation binary32 feasibility extension is malformed");
		m_acceptedStateFeasibilityEnvelope = envelope;
		}

		const char* reconstructionName = isV2 ? "conservative_reconstruction_v2" :
			"conservative_reconstruction_v1";
		const char* fluxProjectionName = isV2 ? "nonadvective_flux_projection_v2" :
			"nonadvective_flux_projection_v1";
		const RISECBOR64::Value* reconstruction = Required(
			record,reconstructionName,RISECBOR64::Value::Map,error);
		const RISECBOR64::Value* fluxProjection = Required(
			record,fluxProjectionName,RISECBOR64::Value::Map,error);
		if( !reconstruction || !fluxProjection ||
			!ValidateNullspaceCertificate(*reconstruction,reconstructionName,
				std::vector<std::string>{"C","H","O"},expectedState,m_reconstruction,error) ||
			!ValidateNullspaceCertificate(*fluxProjection,fluxProjectionName,
				std::vector<std::string>{"C","H","O","sum_constituent_flux"},
				expectedState,m_nonadvectiveFluxProjection,error) ) {
			return false;
		}
		// V1: A 3x8 (nullity 5), C 4x8 (nullity 4).  V2: A 3x10 (nullity 7), C 4x10 (nullity 6).
		if( m_reconstruction.declaredRank != 3 ||
			m_reconstruction.nullity != stateColumns-3u ||
			m_nonadvectiveFluxProjection.declaredRank != 4 ||
			m_nonadvectiveFluxProjection.nullity != stateColumns-4u ||
			m_sootOxidationDelta.size() != speciesCount ) {
			return Fail(error,"methane canonical constraint ranks are not the adopted r56 ranks");
		}
		if( m_reconstruction.constraintMatrix.size() != 3u*stateColumns ||
			m_nonadvectiveFluxProjection.constraintMatrix.size() != 4u*stateColumns ||
			!std::equal(m_reconstruction.constraintMatrix.begin(),
				m_reconstruction.constraintMatrix.end(),
				m_nonadvectiveFluxProjection.constraintMatrix.begin()) ) {
			return Fail(error,"methane A and C do not share the same canonical row basis");
		}
		if( isV2 ) {
			// V2 keeps the source rationals themselves as the authoritative A.
			ExactMatrix storedA, storedC;
			if( !ReadExactMatrix(*reconstruction->Find("constraint_matrix"),storedA,error) ||
				!ReadExactMatrix(*fluxProjection->Find("constraint_matrix"),storedC,error) ||
				storedA.rows != 3u || storedA.columns != stateColumns ||
				storedC.rows != 4u || storedC.columns != stateColumns ) {
				return Fail(error,"V2 canonical constraint matrices are malformed");
			}
			for( std::size_t row=0; row<3; ++row ) {
				for( std::size_t column=0; column<stateColumns; ++column ) {
					if( !ExactRational::Equal(storedA.At(row,column),exactFullA.At(row,column)) ||
						!ExactRational::Equal(storedC.At(row,column),exactFullA.At(row,column)) ) {
						return Fail(error,"V2 canonical A is not the source-rational element/stream matrix");
					}
				}
			}
			for( std::size_t column=0; column<stateColumns; ++column ) {
				if( !ExactRational::Equal(storedC.At(3,column),column < 2u ? ExactRational() : one) ) {
					return Fail(error,"V2 flux constraint does not append the exact sum-J row");
				}
			}
			if( !LoadAdmissibilityBoundsV2(record,expectedState,productH2O,m_speciesOrder,
				m_thermochemistrySpecies,m_temperatureMinK,m_temperatureMaxK,
				m_admissibilityBoundsV2,error) ) return false;
			const RISECBOR64::Value* subdomains = Required(
				record,"lookup_subdomains",RISECBOR64::Value::Map,error);
			double transportMin = 0.0, transportMax = 0.0, opacityMin = 0.0, opacityMax = 0.0;
			std::string lookupPolicy;
			if( !subdomains || subdomains->GetMap().size() != 3 ||
				!ReadDomain(*subdomains,"transport_K",transportMin,transportMax,error) ||
				transportMin != 250.0 || transportMax != 3000.0 ||
				!ReadDomain(*subdomains,"opacity_K",opacityMin,opacityMax,error) ||
				opacityMin != 300.0 || opacityMax != 2500.0 ||
				!ReadText(*subdomains,"out_of_subdomain_policy",lookupPolicy,error) ||
				lookupPolicy != "clamp_lookup_only_preserve_state_temperature" ) {
				return Fail(error,"V2 fuel record lookup subdomains are not [250, 3000] K / [300, 2500] K");
			}
			m_transportLookupMinK = transportMin; m_transportLookupMaxK = transportMax;
			m_opacityLookupMinK = opacityMin; m_opacityLookupMaxK = opacityMax;
			m_schemaVersion = 2u;
			return true;
		}
		for( std::size_t row=0; row<3; ++row ) {
			for( std::size_t column=0; column<8; ++column ) {
				const double sourceValue = static_cast<double>(exactFullA.At(row,column).ToLongDouble());
				const double storedValue = m_reconstruction.constraintMatrix[row*8+column];
				if( storedValue != sourceValue ) {
					return Fail(error,"methane canonical A does not derive by rounding the source rational");
				}
			}
		}
		for( std::size_t column=0; column<8; ++column ) {
			const double expected = column == 0 ? 0.0 : 1.0;
			if( m_nonadvectiveFluxProjection.constraintMatrix[24+column] != expected ) {
				return Fail(error,"methane flux constraint does not append the exact sum-J row");
			}
		}
		// V1 lookup domains: the V1 transport record's [300, 3000] K and HITEMP's
		// [300, 2500] K, both rejected (not clamped) outside.
		m_transportLookupMinK = 300.0; m_transportLookupMaxK = 3000.0;
		m_opacityLookupMinK = 300.0; m_opacityLookupMaxK = 2500.0;
		m_schemaVersion = 1u;
		return true;
	}

	bool FireSimulationMethaneRecord::LoadCanonicalRecord(
		const RISECBOR64::Bytes& bytes,
		std::string* error,
		const FireRecordSchema schema
		)
	{
		FireSimulationMethaneRecord candidate;
		const std::string identity = RISECBOR64::SHA256Hex(bytes);
		const bool v1Identity = identity == kFireSimMethanePhysicalV1SHA256 ||
			identity == kFireSimPropanePhysicalV1SHA256 ||
			identity == kFireSimWoodPhysicalV1SHA256;
		const bool v2Identity = identity == kFireSimMethanePhysicalV2SHA256 ||
			identity == kFireSimPropanePhysicalV2SHA256 ||
			identity == kFireSimWoodPhysicalV2SHA256;
		if( !(v1Identity && SchemaAdmitted(schema,1u)) && !(v2Identity && SchemaAdmitted(schema,2u)) ) {
			*this = FireSimulationMethaneRecord();
			return Fail(error,v2Identity ?
				"fire-simulation fuel record is a Phase 3 V2 record; this reader admits V1 only" :
				v1Identity ? "fire-simulation fuel record is a V1 record; this reader admits V2 only" :
				"fire-simulation methane record is not the adopted physical preset");
		}
		RISECBOR64::Value decoded;
		if( !RISECBOR64::DecodeCanonical(bytes,decoded,error) ||
			!candidate.LoadSemanticRecord(decoded,error) ) {
			*this = FireSimulationMethaneRecord();
			return false;
		}
		if( !SchemaAdmitted(schema,candidate.m_schemaVersion) ) {
			*this = FireSimulationMethaneRecord();
			return Fail(error,"fire-simulation fuel record schema is not the requested one");
		}
		candidate.m_recordBytes = bytes;
		candidate.m_recordId = identity;
		candidate.m_valid = true;
		*this = candidate;
		return true;
	}

	bool FireSimulationMethaneRecord::ValidateSemanticRecordForTest(
		const RISECBOR64::Value& record,
		const FireRecordSchema schema,
		std::string* error )
	{
		FireSimulationMethaneRecord candidate;
		if( !candidate.LoadSemanticRecord(record,error) ) return false;
		return SchemaAdmitted(schema,candidate.m_schemaVersion) ||
			Fail(error,"fire-simulation fuel record schema is not the requested one");
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalV1()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbedded<FireSimulationMethaneRecord>(
				kFireSimMethanePhysicalV1,kFireSimMethanePhysicalV1Size,
				kFireSimMethanePhysicalV1SHA256);
		return record;
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalPropaneV1()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbedded<FireSimulationMethaneRecord>(
				kFireSimPropanePhysicalV1,kFireSimPropanePhysicalV1Size,
				kFireSimPropanePhysicalV1SHA256);
		return record;
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalWoodV1()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbedded<FireSimulationMethaneRecord>(
				kFireSimWoodPhysicalV1,kFireSimWoodPhysicalV1Size,
				kFireSimWoodPhysicalV1SHA256);
		return record;
	}

	const FireSimulationMethaneRecord* FireSimulationMethaneRecord::FindPhysicalFuelById(
		const std::string& fuelId )
	{
		if( fuelId.empty() || fuelId == "methane" ) return &PhysicalV1();
		if( fuelId == "propane" ) return &PhysicalPropaneV1();
		if( fuelId == "wood" ) return &PhysicalWoodV1();
		return 0;
	}

	const FireSimulationMethaneRecord* FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
		const std::string& recordId )
	{
		if( recordId.empty() || recordId == PhysicalV1().RecordId() ) return &PhysicalV1();
		if( recordId == PhysicalPropaneV1().RecordId() ) return &PhysicalPropaneV1();
		if( recordId == PhysicalWoodV1().RecordId() ) return &PhysicalWoodV1();
		return 0;
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalMethaneV2()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbeddedV2<FireSimulationMethaneRecord>(
				kFireSimMethanePhysicalV2,kFireSimMethanePhysicalV2Size,
				kFireSimMethanePhysicalV2SHA256);
		return record;
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalPropaneV2()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbeddedV2<FireSimulationMethaneRecord>(
				kFireSimPropanePhysicalV2,kFireSimPropanePhysicalV2Size,
				kFireSimPropanePhysicalV2SHA256);
		return record;
	}

	const FireSimulationMethaneRecord& FireSimulationMethaneRecord::PhysicalWoodV2()
	{
		static const FireSimulationMethaneRecord record =
			LoadEmbeddedV2<FireSimulationMethaneRecord>(
				kFireSimWoodPhysicalV2,kFireSimWoodPhysicalV2Size,
				kFireSimWoodPhysicalV2SHA256);
		return record;
	}

	const FireSimulationMethaneRecord* FireSimulationMethaneRecord::FindPhysicalFuelV2ById(
		const std::string& fuelId )
	{
		if( fuelId.empty() || fuelId == "methane" ) return &PhysicalMethaneV2();
		if( fuelId == "propane" ) return &PhysicalPropaneV2();
		if( fuelId == "wood" ) return &PhysicalWoodV2();
		return 0;
	}

	const FireSimulationMethaneRecord* FireSimulationMethaneRecord::FindPhysicalFuelV2ByRecordId(
		const std::string& recordId )
	{
		if( recordId.empty() ) return 0;
		if( recordId == PhysicalMethaneV2().RecordId() ) return &PhysicalMethaneV2();
		if( recordId == PhysicalPropaneV2().RecordId() ) return &PhysicalPropaneV2();
		if( recordId == PhysicalWoodV2().RecordId() ) return &PhysicalWoodV2();
		return 0;
	}

	bool FireSimulationMethaneRecord::AdmissibilityRowValuesV2(
		const double* state, const std::size_t count,
		double* rowValues, const std::size_t rowCount,
		std::string* error ) const
	{
		const FireAdmissibilityBoundsV2& bounds = m_admissibilityBoundsV2;
		if( !m_valid || m_schemaVersion != 2u || !state || !rowValues ||
			count != FireAdmissibilityBoundsV2::ColumnCount ||
			rowCount != FireAdmissibilityBoundsV2::RowCount ||
			bounds.coefficients.size() != rowCount*count ) {
			return Fail(error,"V2 admissibility row evaluation input is invalid");
		}
		for( std::size_t row=0; row<rowCount; ++row ) {
			double value = 0.0;
			for( std::size_t column=0; column<count; ++column ) {
				value += bounds.coefficients[row*count+column]*state[column];
			}
			if( !std::isfinite(value) ) return Fail(error,"V2 admissibility row value is non-finite");
			rowValues[row] = value;
		}
		return true;
	}

	bool FireSimulationMethaneRecord::LatentHeatOfVaporizationJPerKG(
		const double temperatureK, double& result, std::string* error ) const
	{
		double vapour = 0.0, liquid = 0.0;
		if( !m_valid || m_schemaVersion != 2u || m_speciesOrder.size() != 8u ) {
			return Fail(error,"latent heat requires a V2 record with H2O(l)");
		}
		if( !SensibleEnthalpyBySpeciesOrderJPerKG(4u,temperatureK,vapour,error) ||
			!SensibleEnthalpyBySpeciesOrderJPerKG(7u,temperatureK,liquid,error) ) return false;
		result = m_liquidWaterLatentHeatReferenceJPerKG+vapour-liquid;
		return std::isfinite(result) || Fail(error,"V2 latent heat is non-finite");
	}

	const FireThermochemistrySpecies* FireSimulationMethaneRecord::FindSpecies(
		const char* id ) const
	{
		if( !m_valid || !id ) return 0;
		for( const FireThermochemistrySpecies& species : m_thermochemistrySpecies ) {
			if( species.id == id ) return &species;
		}
		return 0;
	}

	bool FireSimulationMethaneRecord::CpJPerKGK(
		const char* speciesId, const double temperatureK, double& result,
		std::string* error ) const
	{
		const FireThermochemistrySpecies* species = FindSpecies(speciesId);
		const FireThermochemistrySegment* segment = species ? FindSegment(*species,temperatureK) : 0;
		if( !species ) return Fail(error,"unknown methane thermochemistry species");
		if( !segment ) return Fail(error,"methane thermochemistry lookup is out of domain");
		result = CpOverR(segment->coefficients,temperatureK)*
			kUniversalGasConstantJPerKMolK/species->molecularWeightKGPerKMol;
		return (std::isfinite(result) && result >= segment->certifiedCpLowerJPerKGK) ||
			Fail(error,"methane cp evaluation violated its certificate");
	}

	bool FireSimulationMethaneRecord::CpBySpeciesOrderJPerKGK(
		const double temperatureK, double* result, const std::size_t count,
		std::string* error ) const
	{
		if(!m_valid||!result||count!=m_thermochemistrySpecies.size()||
			!std::isfinite(temperatureK)||temperatureK<=0.0)
			return Fail(error,"methane ordered cp evaluation is invalid");
		for(std::size_t index=0;index<count;++index) {
			const FireThermochemistrySpecies& species=m_thermochemistrySpecies[index];
			const FireThermochemistrySegment* segment=FindSegment(species,temperatureK);
			if(!segment)return Fail(error,"methane thermochemistry lookup is out of domain");
			result[index]=CpOverR(segment->coefficients,temperatureK)*
				kUniversalGasConstantJPerKMolK/species.molecularWeightKGPerKMol;
			if(!std::isfinite(result[index])||result[index]<segment->certifiedCpLowerJPerKGK)
				return Fail(error,"methane cp evaluation violated its certificate");
		}
		return true;
	}

	bool FireSimulationMethaneRecord::SensibleEnthalpyJPerKG(
		const char* speciesId, const double temperatureK, double& result,
		std::string* error ) const
	{
		const FireThermochemistrySpecies* species = FindSpecies(speciesId);
		const FireThermochemistrySegment* segment = species ? FindSegment(*species,temperatureK) : 0;
		if( !species ) return Fail(error,"unknown methane thermochemistry species");
		if( !segment ) return Fail(error,"methane thermochemistry lookup is out of domain");
		result = kUniversalGasConstantJPerKMolK/species->molecularWeightKGPerKMol*
			CpAntiderivativeOverR(segment->coefficients,temperatureK)+
			segment->sensibleEnthalpyOffsetJPerKG;
		return std::isfinite(result) || Fail(error,"methane h_s evaluation is non-finite");
	}

	bool FireSimulationMethaneRecord::SensibleEnthalpyBySpeciesOrderJPerKG(
		const std::size_t speciesIndex,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		if( !m_valid || speciesIndex >= m_thermochemistrySpecies.size() ||
			m_thermochemistrySpecies.size() != m_speciesOrder.size() ) {
			return Fail(error,"methane thermochemistry species-order lookup is invalid");
		}
		const FireThermochemistrySpecies& species=m_thermochemistrySpecies[speciesIndex];
		const FireThermochemistrySegment* segment=FindSegment(species,temperatureK);
		if( !segment ) return Fail(error,"methane thermochemistry lookup is out of domain");
		result=kUniversalGasConstantJPerKMolK/species.molecularWeightKGPerKMol*
			CpAntiderivativeOverR(segment->coefficients,temperatureK)+
			segment->sensibleEnthalpyOffsetJPerKG;
		return std::isfinite(result) || Fail(error,"methane h_s evaluation is non-finite");
	}

	bool FireSimulationMethaneRecord::SensibleEnthalpiesBySpeciesOrderJPerKG(
		const double temperatureK,
		double* result,
		const std::size_t count,
		std::string* error
		) const
	{
		if(!m_valid||!result||count!=m_thermochemistrySpecies.size()||
			!std::isfinite(temperatureK)||temperatureK<=0.0)
			return Fail(error,"methane ordered h_s evaluation is invalid");
		const double inverseTemperature=1.0/temperatureK;
		const double logTemperature=std::log(temperatureK);
		const double temperature2=temperatureK*temperatureK;
		const double temperature3=temperature2*temperatureK;
		const double temperature4=temperature3*temperatureK;
		const double temperature5=temperature4*temperatureK;
		for(std::size_t index=0;index<count;++index) {
			const FireThermochemistrySpecies& species=m_thermochemistrySpecies[index];
			const FireThermochemistrySegment* segment=FindSegment(species,temperatureK);
			if(!segment)return Fail(error,"methane thermochemistry lookup is out of domain");
			const double* a=segment->coefficients;
			const double antiderivative=-a[0]*inverseTemperature+a[1]*logTemperature+
				a[2]*temperatureK+a[3]*temperature2/2.0+a[4]*temperature3/3.0+
				a[5]*temperature4/4.0+a[6]*temperature5/5.0;
			result[index]=kUniversalGasConstantJPerKMolK/
				species.molecularWeightKGPerKMol*antiderivative+
				segment->sensibleEnthalpyOffsetJPerKG;
			if(!std::isfinite(result[index]))return Fail(error,
				"methane h_s evaluation is non-finite");
		}
		return true;
	}

	bool FireSimulationMethaneRecord::MixtureSensibleEnergyJPerM3(
		const std::vector<std::pair<std::string,double> >& massDensities,
		const double temperatureK, double& result, std::string* error ) const
	{
		if(!m_valid)return Fail(error,"methane mixture requires a valid record");
		std::vector<double> ordered(m_thermochemistrySpecies.size(),0.0);
		std::vector<bool> seen(m_thermochemistrySpecies.size(),false);
		for( const auto& entry : massDensities ) {
			std::size_t index=0;
			while(index<m_speciesOrder.size()&&m_speciesOrder[index]!=entry.first)++index;
			if(index>=ordered.size()||seen[index]||entry.second<0.0||
				!std::isfinite(entry.second)) {
				return Fail(error,"methane mixture mass densities are invalid");
			}
			seen[index]=true;ordered[index]=entry.second;
		}
		return MixtureSensibleEnergyBySpeciesOrderJPerM3(ordered.data(),ordered.size(),
			temperatureK,result,error);
	}

	bool FireSimulationMethaneRecord::MixtureSensibleEnergyBySpeciesOrderJPerM3(
		const double* massDensities, const std::size_t count,
		const double temperatureK, double& result, std::string* error ) const
	{
		if(!m_valid||!massDensities||count!=m_thermochemistrySpecies.size())
			return Fail(error,"methane ordered mixture mass densities are invalid");
		result=0.0;double totalMass=0.0;
		double fixedEnthalpy[16]={};std::vector<double> dynamicEnthalpy;
		double* enthalpy=fixedEnthalpy;
		if(count>16){dynamicEnthalpy.assign(count,0.0);enthalpy=dynamicEnthalpy.data();}
		if(!SensibleEnthalpiesBySpeciesOrderJPerKG(temperatureK,enthalpy,count,error))return false;
		for(std::size_t index=0;index<count;++index) {
			const double density=massDensities[index];
			if(density<0.0||!std::isfinite(density))
				return Fail(error,"methane ordered mixture mass densities are invalid");
			if(density==0.0) continue;
			result+=density*enthalpy[index];totalMass+=density;
			if(!std::isfinite(result)||!std::isfinite(totalMass))
				return Fail(error,"methane mixture accumulation overflowed");
		}
		return totalMass>0.0||Fail(error,"methane mixture is empty");
	}

	bool FireSimulationMethaneRecord::InvertMixtureTemperatureK(
		const std::vector<std::pair<std::string,double> >& massDensities,
		const double sensibleEnergy, double& result, std::string* error ) const
	{
		if(!m_valid)return Fail(error,"methane inversion requires a valid record");
		std::vector<double> ordered(m_thermochemistrySpecies.size(),0.0);
		std::vector<bool> seen(m_thermochemistrySpecies.size(),false);
		for( const auto& entry : massDensities ) {
			std::size_t index=0;
			while(index<m_speciesOrder.size()&&m_speciesOrder[index]!=entry.first)++index;
			if(index>=ordered.size()||seen[index]||entry.second<0.0||!std::isfinite(entry.second))
				return Fail(error,"methane inversion composition is invalid");
			seen[index]=true;ordered[index]=entry.second;
		}
		return InvertMixtureTemperatureBySpeciesOrderK(ordered.data(),ordered.size(),
			sensibleEnergy,result,error);
	}

	bool FireSimulationMethaneRecord::InvertMixtureTemperatureBySpeciesOrderK(
		const double* massDensities, const std::size_t count,
		const double sensibleEnergy, double& result, std::string* error ) const
	{
		if(!m_valid||!massDensities||count!=m_thermochemistrySpecies.size())
			return Fail(error,"methane ordered inversion composition is invalid");
		double lower=0.0,upper=std::numeric_limits<double>::max(),positiveMass=0.0;
		for(std::size_t index=0;index<count;++index) {
			const double density=massDensities[index];
			const FireThermochemistrySpecies& species=m_thermochemistrySpecies[index];
			if(density<0.0||!std::isfinite(density))
				return Fail(error,"methane ordered inversion composition is invalid");
			if(density==0.0) continue;
			positiveMass+=density;
			lower=std::max(lower,species.segments.front().temperatureMinK);
			upper=std::min(upper,species.segments.back().temperatureMaxK);
		}
		double lowEnergy=0.0,highEnergy=0.0;
		if(!std::isfinite(sensibleEnergy)||!std::isfinite(positiveMass)||positiveMass<=0.0||
			lower>=upper||!MixtureSensibleEnergyBySpeciesOrderJPerM3(massDensities,count,
				lower,lowEnergy,error)||!MixtureSensibleEnergyBySpeciesOrderJPerM3(
					massDensities,count,upper,highEnergy,error)) return false;
		if(sensibleEnergy<lowEnergy||sensibleEnergy>highEnergy)
			return Fail(error,"methane sensible energy is outside its inversion bracket");
		for(unsigned int iteration=0;iteration<96;++iteration) {
			const double midpoint=0.5*(lower+upper);double energy=0.0;
			if(midpoint==lower||midpoint==upper){result=midpoint;return true;}
			if(!MixtureSensibleEnergyBySpeciesOrderJPerM3(massDensities,count,midpoint,
				energy,error))return false;
			if(energy<sensibleEnergy)lower=midpoint;else upper=midpoint;
		}
		result=0.5*(lower+upper);return true;
	}

	// Enforces the single r60 admissibility gate over [rhoTotalZ, 7 species, Hs]:
	// non-negative mass/species, mass closure, enthalpy bracket, and certified
	// affine C/H/O constraint rows within kappa * eps * scale.
	bool FireSimulationMethaneRecord::AcceptedConservativeStateAdmissibleByComponentOrder(
		const double* state,const std::size_t count,
		const double* lowerEnthalpy,const double* upperEnthalpy,
		const std::size_t enthalpyCount,
		const FireStateProducerPrecision producerPrecision,std::string* error ) const
	{
		if(!m_valid||!state||count!=9u||!lowerEnthalpy||!upperEnthalpy||
			enthalpyCount!=7u||
			(producerPrecision!=FireStateProducerPrecision::Binary32&&
				producerPrecision!=FireStateProducerPrecision::Binary64))
			return Fail(error,"methane accepted-state input is invalid");
		for(std::size_t component=0u;component<count;++component)
			if(!std::isfinite(state[component]))
				return Fail(error,"methane accepted state is non-finite");
		const double epsilon=producerPrecision==FireStateProducerPrecision::Binary32?
			static_cast<double>(std::numeric_limits<float>::epsilon()):
			std::numeric_limits<double>::epsilon();
		const double kappa=producerPrecision==FireStateProducerPrecision::Binary32?
			m_acceptedStateFeasibilityEnvelope.kappaEpsilon32:
			m_acceptedStateFeasibilityEnvelope.kappaEpsilon64;
		const double roundoffFactor=kappa*epsilon;
		if(!(roundoffFactor>0.0)||!std::isfinite(roundoffFactor))
			return Fail(error,"methane accepted-state envelope is invalid");
		double totalMass=0.0,massScale=std::fabs(state[0]);
		for(std::size_t species=0u;species<7u;++species){
			totalMass+=state[1u+species];massScale+=std::fabs(state[1u+species]);
		}
		if(!(totalMass>0.0)||!std::isfinite(totalMass))
			return Fail(error,"methane accepted state has no finite positive mass");
		massScale=std::max(1.0,massScale);
		double energyScale=std::fabs(state[8]);
		for(std::size_t species=0u;species<7u;++species){
			energyScale+=std::fabs(lowerEnthalpy[species]*state[1u+species]);
			energyScale+=std::fabs(upperEnthalpy[species]*state[1u+species]);
		}
		energyScale=std::max(1.0,energyScale);
		auto admissible=[&](const double value,const double scale){
			return std::isfinite(value)&&value<=roundoffFactor*scale;
		};
		if(!admissible(-state[0],massScale))return Fail(error,
			"methane accepted state violates the single r60 feasibility envelope");
		double closure=state[0];
		for(std::size_t species=0u;species<7u;++species){
			closure-=state[1u+species];
			if(!admissible(-state[1u+species],massScale))return Fail(error,
				"methane accepted state violates the single r60 feasibility envelope");
		}
		if(!admissible(closure,massScale))return Fail(error,
			"methane accepted state violates the single r60 feasibility envelope");
		double below=-state[8],above=state[8];
		for(std::size_t species=0u;species<7u;++species){
			below+=lowerEnthalpy[species]*state[1u+species];
			above-=upperEnthalpy[species]*state[1u+species];
		}
		if(!admissible(below,energyScale)||!admissible(above,energyScale))return Fail(error,
			"methane accepted state violates the single r60 feasibility envelope");
		const FireCertifiedNullspace& rows=m_reconstruction;
		if(rows.stateDimension>8u||rows.constraintMatrix.size()!=
			rows.constraintRows*rows.stateDimension)return Fail(error,
			"methane accepted-state affine certificate is invalid");
		for(std::size_t row=0u;row<rows.constraintRows;++row){
			double residual=0.0,scale=0.0;
			for(std::size_t column=0u;column<rows.stateDimension;++column){
				const double term=rows.constraintMatrix[row*rows.stateDimension+column]*state[column];
				residual+=term;scale+=std::fabs(term);
			}
			if(!std::isfinite(residual)||std::fabs(residual)>
				roundoffFactor*std::max(1.0,scale))return Fail(error,
				"methane accepted state violates the certified affine rows");
		}
		return true;
	}

	bool FireSimulationMethaneRecord::AcceptedConservativeVolumeRatioByComponentOrder(
		const double* state,const std::size_t count,
		const FireStateProducerPrecision producerPrecision,double& result,
		std::string* error ) const
	{
		double temperature=0.0;
		return InvertAcceptedConservativeStateByComponentOrder(state,count,
			m_temperatureMinK,m_temperatureMaxK,producerPrecision,temperature,result,error);
	}

	// Exact linearized volume-expansion divergence tangent (1/s) from a physical
	// conservative state rate dQ/dt using positive-part gas properties and cp.
	bool FireSimulationMethaneRecord::DivergenceFromDiscreteRateByComponentOrder(
		const double* state,const std::size_t stateCount,const double* rate,
		const std::size_t rateCount,const double temperatureK,
		const FireStateProducerPrecision producerPrecision,double& result,
		std::string* error ) const
	{
		result=0.0;
		if(!m_valid||m_speciesOrder.size()!=7u||!state||!rate||stateCount!=9u||rateCount!=9u||
			!std::isfinite(temperatureK)||temperatureK<=0.0)return Fail(error,
				"methane discrete-rate divergence input is invalid");
		std::array<double,7> lowerEnthalpy,upperEnthalpy;
		if(!SensibleEnthalpiesBySpeciesOrderJPerKG(m_temperatureMinK,
			lowerEnthalpy.data(),lowerEnthalpy.size(),error)||
			!SensibleEnthalpiesBySpeciesOrderJPerKG(m_temperatureMaxK,
				upperEnthalpy.data(),upperEnthalpy.size(),error)||
			!AcceptedConservativeStateAdmissibleByComponentOrder(state,stateCount,
				lowerEnthalpy.data(),upperEnthalpy.data(),lowerEnthalpy.size(),
				producerPrecision,error))return false;
		std::array<double,7> propertyDensities;
		for(std::size_t species=0u;species<propertyDensities.size();++species)
			propertyDensities[species]=std::max(0.0,state[1u+species]);
		double gasDensity=0.0,inverseMeanWeightSum=0.0;
		for(std::size_t species=0u;species<6u;++species){
			const double density=propertyDensities[species];
			gasDensity+=density;
			inverseMeanWeightSum+=density/
				m_thermochemistrySpecies[species].molecularWeightKGPerKMol;
		}
		if(!(gasDensity>0.0)||!(inverseMeanWeightSum>0.0)||
			!std::isfinite(gasDensity)||!std::isfinite(inverseMeanWeightSum))return Fail(error,
				"methane discrete-rate divergence has an invalid gas state");
		const double meanWeight=gasDensity/inverseMeanWeightSum;
		std::array<double,7> enthalpy={{}};
		double heatCapacity=0.0;
		for(std::size_t species=0u;species<propertyDensities.size();++species){
			double cp=0.0;
			if(!CpJPerKGK(m_speciesOrder[species].c_str(),temperatureK,cp,error)||
				!SensibleEnthalpyJPerKG(m_speciesOrder[species].c_str(),temperatureK,enthalpy[species],error))
				return false;
			heatCapacity+=propertyDensities[species]*cp;
		}
		if(!(heatCapacity>0.0)||!std::isfinite(heatCapacity))return Fail(error,
			"methane discrete-rate divergence lacks positive C_T");
		const double heatCapacityTemperature=heatCapacity*temperatureK;
		double candidate=rate[8u]/heatCapacityTemperature;
		for(std::size_t species=0u;species<6u;++species)
			candidate+=(meanWeight/(gasDensity*
				FindSpecies(m_speciesOrder[species].c_str())->molecularWeightKGPerKMol)-
				enthalpy[species]/heatCapacityTemperature)*rate[1u+species];
		candidate-=enthalpy[6u]/heatCapacityTemperature*rate[7u];
		if(!std::isfinite(candidate))return Fail(error,
			"methane discrete-rate divergence overflowed");
		result=candidate;return true;
	}

	// Certifies positive mixture heat capacity over [lowerTemperatureK, upperTemperatureK],
	// clamps boundary energies within the r60 roundoff tolerance, otherwise runs
	// 96-iteration bisection on signed-density sensible energy and computes p/P0.
	bool FireSimulationMethaneRecord::InvertAcceptedConservativeStateByComponentOrder(
		const double* state,const std::size_t count,const double lowerTemperatureK,
		const double upperTemperatureK,const FireStateProducerPrecision producerPrecision,
		double& temperature,double& pressureRatio,std::string* error ) const
	{
		temperature=0.0;pressureRatio=0.0;
		double candidateTemperature=0.0,candidatePressureRatio=0.0;
		if(!state||count!=9u||!std::isfinite(lowerTemperatureK)||
			!std::isfinite(upperTemperatureK)||lowerTemperatureK<m_temperatureMinK||
			upperTemperatureK>m_temperatureMaxK||lowerTemperatureK>=upperTemperatureK)
			return Fail(error,"methane accepted inversion input is invalid");
		const double* massDensities=state+1u;
		const std::size_t speciesCount=7u;
		const double sensibleEnergy=state[8u];
		std::array<double,7> lowerEnthalpy,upperEnthalpy;
		if(!SensibleEnthalpiesBySpeciesOrderJPerKG(lowerTemperatureK,
			lowerEnthalpy.data(),speciesCount,error)||
			!SensibleEnthalpiesBySpeciesOrderJPerKG(upperTemperatureK,
				upperEnthalpy.data(),speciesCount,error)||
			!AcceptedConservativeStateAdmissibleByComponentOrder(state,count,
				lowerEnthalpy.data(),upperEnthalpy.data(),speciesCount,
				producerPrecision,error))return false;
		auto signedEnergy=[&](const double temperature,double& energy){
			std::array<double,7> enthalpy;
			if(!SensibleEnthalpiesBySpeciesOrderJPerKG(temperature,enthalpy.data(),speciesCount,
				error))return false;
			energy=0.0;
			for(std::size_t species=0u;species<speciesCount;++species){
				if(!std::isfinite(massDensities[species]))return false;
				energy+=massDensities[species]*enthalpy[species];
			}
			return std::isfinite(energy);
		};
		double lowerEnergy=0.0,upperEnergy=0.0;
		if(!signedEnergy(lowerTemperatureK,lowerEnergy)||
			!signedEnergy(upperTemperatureK,upperEnergy))
			return Fail(error,"methane accepted volume-ratio energy overflowed");
		double cpLower=0.0;
		for(std::size_t speciesIndex=0u;speciesIndex<speciesCount;++speciesIndex){
			const FireThermochemistrySpecies& species=m_thermochemistrySpecies[speciesIndex];
			double speciesLower=std::numeric_limits<double>::infinity(),speciesUpper=0.0;
			for(const FireThermochemistrySegment& segment:species.segments)if(
				segment.temperatureMaxK>=lowerTemperatureK&&
				segment.temperatureMinK<=upperTemperatureK){
				speciesLower=std::min(speciesLower,segment.certifiedCpLowerJPerKGK);
				const double boundedLower=std::max(lowerTemperatureK,segment.temperatureMinK);
				const double boundedUpper=std::min(upperTemperatureK,segment.temperatureMaxK);
				double absolutePolynomial=std::fabs(segment.coefficients[0])/
					(boundedLower*boundedLower)+std::fabs(segment.coefficients[1])/boundedLower+
					std::fabs(segment.coefficients[2]);
				double power=boundedUpper;
				for(std::size_t coefficient=3u;coefficient<7u;++coefficient){
					absolutePolynomial+=std::fabs(segment.coefficients[coefficient])*power;
					power*=boundedUpper;
				}
				speciesUpper=std::max(speciesUpper,absolutePolynomial*8314.46261815324/
					species.molecularWeightKGPerKMol);
			}
			if(!std::isfinite(speciesLower)||!std::isfinite(speciesUpper))return Fail(error,
				"methane accepted inversion heat-capacity certificate is invalid");
			cpLower+=massDensities[speciesIndex]>=0.0?
				massDensities[speciesIndex]*speciesLower:
				massDensities[speciesIndex]*speciesUpper;
		}
		if(!(cpLower>0.0)||!std::isfinite(cpLower))return Fail(error,
			"methane accepted inversion lacks a positive certified heat capacity");
		double scale=std::fabs(sensibleEnergy);
		for(std::size_t species=0u;species<speciesCount;++species){
			scale+=std::fabs(lowerEnthalpy[species]*massDensities[species]);
			scale+=std::fabs(upperEnthalpy[species]*massDensities[species]);
		}
		scale=std::max(1.0,scale);
		const double epsilon=producerPrecision==FireStateProducerPrecision::Binary32?
			static_cast<double>(std::numeric_limits<float>::epsilon()):
			std::numeric_limits<double>::epsilon();
		const double kappa=producerPrecision==FireStateProducerPrecision::Binary32?
			m_acceptedStateFeasibilityEnvelope.kappaEpsilon32:
			m_acceptedStateFeasibilityEnvelope.kappaEpsilon64;
		const double tolerance=kappa*epsilon*scale;
		if(!std::isfinite(tolerance)||tolerance<=0.0)
			return Fail(error,"methane accepted volume-ratio envelope is invalid");
		if(sensibleEnergy<=lowerEnergy+tolerance)candidateTemperature=lowerTemperatureK;
		else if(sensibleEnergy>=upperEnergy-tolerance)candidateTemperature=upperTemperatureK;
		else {
			double lower=lowerTemperatureK,upper=upperTemperatureK;
			for(unsigned int iteration=0u;iteration<96u;++iteration){
				const double midpoint=0.5*(lower+upper);double energy=0.0;
				if(midpoint==lower||midpoint==upper){candidateTemperature=midpoint;break;}
				if(!signedEnergy(midpoint,energy))return Fail(error,
					"methane accepted volume-ratio inversion overflowed");
				if(energy<sensibleEnergy)lower=midpoint;else upper=midpoint;
				candidateTemperature=0.5*(lower+upper);
			}
		}
		if(!std::isfinite(candidateTemperature)||candidateTemperature<=0.0)
			return Fail(error,"methane accepted volume-ratio temperature is invalid");
		if(!AcceptedConservativePressureRatioAtTemperatureByComponentOrder(state,count,
			candidateTemperature,producerPrecision,candidatePressureRatio,error))return false;
		temperature=candidateTemperature;pressureRatio=candidatePressureRatio;return true;
	}

	bool FireSimulationMethaneRecord::
		AcceptedConservativePressureRatioAtTemperatureByComponentOrder(
		const double* state,const std::size_t count,const double temperature,
		const FireStateProducerPrecision producerPrecision,double& pressureRatio,
		std::string* error ) const
	{
		pressureRatio=0.0;
		if(!state||count!=9u||!std::isfinite(temperature)||temperature<=0.0)
			return Fail(error,"methane accepted pressure-ratio input is invalid");
		std::array<double,7> lowerEnthalpy,upperEnthalpy;
		if(!SensibleEnthalpiesBySpeciesOrderJPerKG(m_temperatureMinK,
			lowerEnthalpy.data(),lowerEnthalpy.size(),error)||
			!SensibleEnthalpiesBySpeciesOrderJPerKG(m_temperatureMaxK,
				upperEnthalpy.data(),upperEnthalpy.size(),error)||
			!AcceptedConservativeStateAdmissibleByComponentOrder(state,count,
				lowerEnthalpy.data(),upperEnthalpy.data(),lowerEnthalpy.size(),
				producerPrecision,error))return false;
		double gasDensity=0.0,molarDensity=0.0;
		for(std::size_t species=0u;species<6u;++species){
			const double density=std::max(0.0,state[1u+species]);
			gasDensity+=density;
			molarDensity+=density/
				m_thermochemistrySpecies[species].molecularWeightKGPerKMol;
		}
		if(!(gasDensity>0.0)||!(molarDensity>0.0)||!std::isfinite(gasDensity)||
			!std::isfinite(molarDensity))return Fail(error,
				"methane accepted pressure ratio has no positive gas density");
		const double meanMolecularWeight=gasDensity/molarDensity;
		const double representedPressure=gasDensity*8314.46261815324*temperature/
			meanMolecularWeight;
		pressureRatio=representedPressure/m_pressurePa;
		return (std::isfinite(pressureRatio)&&pressureRatio>0.0)||
			Fail(error,"methane accepted pressure ratio is invalid");
	}

	bool FireSimulationMethaneRecord::ResolveRadiativeFraction(
		const char* caseRecordId,
		const bool hasCaseOverride,
		const double caseOverride,
		double& result,
		std::string* error
		) const
	{
		if( !m_valid ) return Fail(error,"methane radiative fraction requires a valid fuel record");
		if( !hasCaseOverride ) {
			result = m_defaultRadiativeFraction;
			return true;
		}
		const std::string identity = caseRecordId ? caseRecordId : "";
		if( identity.size() != 64 || !std::all_of(identity.begin(),identity.end(),
			[]( const char value ) { return (value >= '0' && value <= '9') ||
				(value >= 'a' && value <= 'f'); }) ||
			!std::isfinite(caseOverride) || caseOverride < 0.0 || caseOverride > 1.0 ) {
			return Fail(error,"methane radiative-fraction override lacks a canonical case record");
		}
		result = caseOverride;
		return true;
	}

	bool FireSimulationMethaneRecord::ResolveSootDensityKGPerM3(
		const FireOpticsPreset& optics,
		double& result,
		std::string* error
		) const
	{
		const bool matchesPinned =
			optics.RecordName() == m_sootDensityOpticsRecordName &&
			optics.RecordId() == m_sootDensityOpticsRecordId;
		const bool matchesQualifiedV2Superset =
			optics.RecordId() == FireOpticsPreset::PredictiveWithWaterMistV2().RecordId() &&
			optics.HasWaterMistOptics() &&
			FireOpticsPreset::PredictiveV1().RecordName() == m_sootDensityOpticsRecordName &&
			FireOpticsPreset::PredictiveV1().RecordId() == m_sootDensityOpticsRecordId &&
			optics.SootDensityKgM3() == FireOpticsPreset::PredictiveV1().SootDensityKgM3();
		if( !m_valid || !optics.IsValid() || optics.IsSynthetic() ||
			(!matchesPinned && !matchesQualifiedV2Superset) ) {
			return Fail(error,"methane soot density reference does not resolve to the adopted optics record");
		}
		result = optics.SootDensityKgM3();
		return (result > 0.0 && std::isfinite(result)) ||
			Fail(error,"methane referenced soot density is invalid");
	}

	// ==================================================================
	// FireSimulationSolverFixtureRecords: pinned synthetic RED fixtures
	// ==================================================================
	const RISECBOR64::Bytes& FireSimulationSolverFixtureRecords::NearRankDeficientV1()
	{
		static const RISECBOR64::Bytes bytes(kFireSimSolverNearRankDeficientFixtureV1,
			kFireSimSolverNearRankDeficientFixtureV1+
			kFireSimSolverNearRankDeficientFixtureV1Size);
		return bytes;
	}

	const RISECBOR64::Bytes& FireSimulationSolverFixtureRecords::CorrectRankWrongSubspaceV1()
	{
		static const RISECBOR64::Bytes bytes(kFireSimSolverWrongSubspaceFixtureV1,
			kFireSimSolverWrongSubspaceFixtureV1+
			kFireSimSolverWrongSubspaceFixtureV1Size);
		return bytes;
	}

	bool FireSimulationSolverFixtureRecords::RejectsCandidateCertificate(
		const RISECBOR64::Bytes& bytes,
		std::string* error
		)
	{
		const std::string identity = RISECBOR64::SHA256Hex(bytes);
		const bool nearRank = identity == kFireSimSolverNearRankDeficientFixtureV1SHA256;
		const bool wrongSubspace = identity == kFireSimSolverWrongSubspaceFixtureV1SHA256;
		if( !nearRank && !wrongSubspace ) {
			return Fail(error,"fire-simulation solver fixture is not an adopted RED input");
		}
		RISECBOR64::Value decoded;
		std::string recordClass, fixtureKind, expectedOutcome;
		const RISECBOR64::Value* candidate = 0;
		if( !RISECBOR64::DecodeCanonical(bytes,decoded,error) ||
			!ReadText(decoded,"record_class",recordClass,error) ||
			recordClass != "synthetic_verification_fixture" ||
			!ReadText(decoded,"fixture_kind",fixtureKind,error) ||
			!ReadText(decoded,"expected_outcome",expectedOutcome,error) ||
			!(candidate = Required(decoded,"candidate_certificate",
				RISECBOR64::Value::Map,error)) ) {
			return false;
		}
		FireCertifiedNullspace ignored;
		std::string rejection;
		const bool accepted = nearRank ? ValidateNullspaceCertificate(*candidate,
			"conservative_reconstruction_v1",std::vector<std::string>{"r0","r1"},
			std::vector<std::string>{"x0","x1"},ignored,&rejection) :
			ValidateNullspaceCertificate(*candidate,"nonadvective_flux_projection_v1",
				std::vector<std::string>{"r0"},
				std::vector<std::string>{"x0","x1","x2"},ignored,&rejection);
		const bool intended = nearRank ?
			(fixtureKind == "declared_rank_too_low" &&
			 expectedOutcome == "reject_exact_rank_certificate" &&
			 rejection.find("exact nullspace certificate is false") != std::string::npos) :
			(fixtureKind == "correct_rank_wrong_numerical_subspace" &&
			 expectedOutcome == "reject_projector_subspace_certificate" &&
			 rejection.find("exceeds its fp64 envelope") != std::string::npos);
		if( accepted || !intended ) {
			return Fail(error,"fire-simulation solver fixture did not reach its intended certificate rejection");
		}
		return true;
	}

	// ==================================================================
	// FireSimulationPhaseThermochemistryRecordV2: Phase 3 gas/aerosol subsets
	// ==================================================================
	FireSimulationPhaseThermochemistryRecordV2::FireSimulationPhaseThermochemistryRecordV2() :
		m_valid(false), m_phase(Phase::Invalid), m_temperatureMinK(0.0), m_temperatureMaxK(0.0)
	{
	}

	// The record carries a schema-2 header, the [250, 5000] K common domain and
	// species of one phase class, each validated with the V2 fuel-record species
	// reader (replayed V2 cp lower bounds, C0 h_s, h_s(300 K) = 0).
	bool FireSimulationPhaseThermochemistryRecordV2::LoadCanonicalRecord(
		const RISECBOR64::Bytes& bytes,
		std::string* error
		)
	{
		*this = FireSimulationPhaseThermochemistryRecordV2();
		const std::string identity = RISECBOR64::SHA256Hex(bytes);
		const char* pinned[] = {
			kFireSimGasMethaneV2SHA256, kFireSimGasPropaneV2SHA256, kFireSimGasWoodV2SHA256,
			kFireSimAerosolMethaneV2SHA256, kFireSimAerosolPropaneV2SHA256,
			kFireSimAerosolWoodV2SHA256
		};
		bool known = false;
		for( const char* digest : pinned ) known = known || identity == digest;
		if( !known ) return Fail(error,"V2 phase thermochemistry record is not an adopted record");
		RISECBOR64::Value record;
		FireSimulationPhaseThermochemistryRecordV2 candidate;
		if( !RISECBOR64::DecodeCanonical(bytes,record,error) ||
			!candidate.LoadSemanticRecord(record,error) ) return false;
		candidate.m_recordBytes = bytes;
		candidate.m_recordId = identity;
		candidate.m_valid = true;
		*this = candidate;
		return true;
	}

	bool FireSimulationPhaseThermochemistryRecordV2::ValidateSemanticRecordForTest(
		const RISECBOR64::Value& record,
		std::string* error )
	{
		FireSimulationPhaseThermochemistryRecordV2 candidate;
		return candidate.LoadSemanticRecord(record,error);
	}

	bool FireSimulationPhaseThermochemistryRecordV2::LoadSemanticRecord(
		const RISECBOR64::Value& record,
		std::string* error )
	{
		FireSimulationPhaseThermochemistryRecordV2& candidate = *this;
		std::string kind, status;
		if( !ValidateSchemaHeader(record,error,2u) || record.GetMap().size() != 7 ||
			!ReadText(record,"record_kind",kind,error) ||
			(kind != "fire_sim_gas_thermochemistry_v2" &&
				kind != "fire_sim_aerosol_thermochemistry_v2") ||
			!ReadText(record,"record_name",candidate.m_recordName,error) ||
			!ReadText(record,"record_status",status,error) || status != "preview_only" ||
			!ReadText(record,"source_snapshot_sha256",candidate.m_sourceSnapshot,error) ||
			!ReadDomain(record,"common_temperature_domain_K",candidate.m_temperatureMinK,
				candidate.m_temperatureMaxK,error) ||
			candidate.m_temperatureMinK != 250.0 || candidate.m_temperatureMaxK != 5000.0 ) {
			return Fail(error,"V2 phase thermochemistry record header is invalid");
		}
		candidate.m_phase = kind == "fire_sim_gas_thermochemistry_v2" ? Phase::Gas : Phase::Aerosol;
		const RISECBOR64::Value* encodedSpecies = Required(
			record,"species",RISECBOR64::Value::Array,error);
		if( !encodedSpecies || encodedSpecies->GetArray().empty() ||
			encodedSpecies->GetArray().size() > 16 ) {
			return Fail(error,"V2 phase thermochemistry species list is invalid");
		}
		std::set<std::string> ids;
		std::size_t certificateWork = 0u;
		for( const RISECBOR64::Value& encoded : encodedSpecies->GetArray() ) {
			std::string id;
			FireThermochemistrySpecies species;
			if( !ReadText(encoded,"species_id",id,error) || !ids.insert(id).second ||
				((candidate.m_phase == Phase::Aerosol) != (id == "C(gr)" || id == "H2O(l)")) ) {
				return Fail(error,"V2 phase thermochemistry species is duplicated or in the wrong phase");
			}
			if( !ReadMethaneThermochemistrySpecies(encoded,id,candidate.m_temperatureMinK,
					candidate.m_temperatureMaxK,300.0,species,error,2u,&certificateWork) ) return false;
			candidate.m_species.push_back(species);
		}
		return true;
	}

	namespace
	{
		// The embedded phase record, accepted only when every species equals the
		// same-named species of the V2 fuel record bit for bit.
		FireSimulationPhaseThermochemistryRecordV2 LoadPhaseRecordV2(
			const unsigned char* bytes, const std::size_t size, const char* expectedId,
			const FireSimulationMethaneRecord& fuel )
		{
			FireSimulationPhaseThermochemistryRecordV2 record =
				LoadEmbedded<FireSimulationPhaseThermochemistryRecordV2>(bytes,size,expectedId);
			if( !record.IsValid() || !fuel.IsValid() || fuel.SchemaVersion() != 2u ) {
				return FireSimulationPhaseThermochemistryRecordV2();
			}
			// The record covers exactly its phase of the fuel: the six gas species, or
			// C(gr) and H2O(l).
			const bool gasRecord = record.RecordPhase() ==
				FireSimulationPhaseThermochemistryRecordV2::Phase::Gas;
			std::size_t expectedCount = 0u;
			for( const std::string& id : fuel.SpeciesOrder() ) {
				const bool condensed = id == "C(gr)" || id == "H2O(l)";
				if( condensed == gasRecord ) continue;
				++expectedCount;
				if( !record.FindSpecies(id.c_str()) ) return FireSimulationPhaseThermochemistryRecordV2();
			}
			if( record.Species().size() != expectedCount ) return FireSimulationPhaseThermochemistryRecordV2();
			for( const FireThermochemistrySpecies& species : record.Species() ) {
				const FireThermochemistrySpecies* match = fuel.FindSpecies(species.id.c_str());
				if( !match || match->molecularWeightKGPerKMol != species.molecularWeightKGPerKMol ||
					match->formationEnthalpyJPerKMol != species.formationEnthalpyJPerKMol ||
					match->segments.size() != species.segments.size() ) {
					return FireSimulationPhaseThermochemistryRecordV2();
				}
				for( std::size_t index=0; index<species.segments.size(); ++index ) {
					if( std::memcmp(&match->segments[index],&species.segments[index],
						sizeof(FireThermochemistrySegment)) != 0 ) {
						return FireSimulationPhaseThermochemistryRecordV2();
					}
				}
			}
			return record;
		}
	}

	const FireSimulationPhaseThermochemistryRecordV2& FireSimulationPhaseThermochemistryRecordV2::GasV2(
		const std::string& fuelId )
	{
		static const FireSimulationPhaseThermochemistryRecordV2 methane = LoadPhaseRecordV2(
			kFireSimGasMethaneV2,kFireSimGasMethaneV2Size,kFireSimGasMethaneV2SHA256,
			FireSimulationMethaneRecord::PhysicalMethaneV2());
		static const FireSimulationPhaseThermochemistryRecordV2 propane = LoadPhaseRecordV2(
			kFireSimGasPropaneV2,kFireSimGasPropaneV2Size,kFireSimGasPropaneV2SHA256,
			FireSimulationMethaneRecord::PhysicalPropaneV2());
		static const FireSimulationPhaseThermochemistryRecordV2 wood = LoadPhaseRecordV2(
			kFireSimGasWoodV2,kFireSimGasWoodV2Size,kFireSimGasWoodV2SHA256,
			FireSimulationMethaneRecord::PhysicalWoodV2());
		static const FireSimulationPhaseThermochemistryRecordV2 invalid;
		if( fuelId.empty() || fuelId == "methane" ) return methane;
		if( fuelId == "propane" ) return propane;
		if( fuelId == "wood" ) return wood;
		return invalid;
	}

	const FireSimulationPhaseThermochemistryRecordV2& FireSimulationPhaseThermochemistryRecordV2::AerosolV2(
		const std::string& fuelId )
	{
		static const FireSimulationPhaseThermochemistryRecordV2 methane = LoadPhaseRecordV2(
			kFireSimAerosolMethaneV2,kFireSimAerosolMethaneV2Size,kFireSimAerosolMethaneV2SHA256,
			FireSimulationMethaneRecord::PhysicalMethaneV2());
		static const FireSimulationPhaseThermochemistryRecordV2 propane = LoadPhaseRecordV2(
			kFireSimAerosolPropaneV2,kFireSimAerosolPropaneV2Size,kFireSimAerosolPropaneV2SHA256,
			FireSimulationMethaneRecord::PhysicalPropaneV2());
		static const FireSimulationPhaseThermochemistryRecordV2 wood = LoadPhaseRecordV2(
			kFireSimAerosolWoodV2,kFireSimAerosolWoodV2Size,kFireSimAerosolWoodV2SHA256,
			FireSimulationMethaneRecord::PhysicalWoodV2());
		static const FireSimulationPhaseThermochemistryRecordV2 invalid;
		if( fuelId.empty() || fuelId == "methane" ) return methane;
		if( fuelId == "propane" ) return propane;
		if( fuelId == "wood" ) return wood;
		return invalid;
	}

	const FireThermochemistrySpecies* FireSimulationPhaseThermochemistryRecordV2::FindSpecies(
		const char* id ) const
	{
		if( !m_valid || !id ) return 0;
		for( const FireThermochemistrySpecies& species : m_species ) {
			if( species.id == id ) return &species;
		}
		return 0;
	}

	// ==================================================================
	// FireSimulationThermochemistryRecord: open NASA-9 species subset
	// ==================================================================
	FireSimulationThermochemistryRecord::FireSimulationThermochemistryRecord() :
		m_valid(false), m_temperatureMinK(0.0), m_temperatureMaxK(0.0),
		m_referenceTemperatureK(0.0)
	{
	}

	bool FireSimulationThermochemistryRecord::LoadSemanticRecord(
		const RISECBOR64::Value& record,
		std::string* error
		)
	{
		std::string kind, status, schema, version;
		if( !ValidateSchemaHeader(record,error) ||
			!ReadText(record,"record_kind",kind,error) ||
				kind != "fire_sim_thermochemistry_property_subset" ||
			!ReadText(record,"record_name",m_recordName,error) ||
			!ReadText(record,"version",version,error) ||
			!ReadText(record,"record_status",status,error) || status != "preview_only" ||
			!ReadText(record,"provenance_schema",schema,error) ||
			schema != "fire-optics-canonical-provenance-schema-v1" ||
			!ReadDomain(record,"common_temperature_domain_K",m_temperatureMinK,m_temperatureMaxK,error) ||
			!ReadEnvelope(record,"reference_temperature_K",m_referenceTemperatureK,error) ||
			!ValidateMeasuredCondensedOrganics(record,error) ||
			!ValidateMissingThermochemistryRecords(record,error) ||
			!ReadBlockers(record,m_predictiveBlockers,error) ) {
			return false;
		}
		if( version != "1.0.0-preview.1" ) {
			return Fail(error,"fire-simulation thermochemistry version is unsupported");
		}
		if( m_referenceTemperatureK < m_temperatureMinK ||
			m_referenceTemperatureK > m_temperatureMaxK ) {
			return Fail(error,"fire-simulation reference temperature is outside the common domain");
		}
		const RISECBOR64::Value* encodedSpecies = Required(
			record,"species",RISECBOR64::Value::Array,error);
		if( !encodedSpecies || encodedSpecies->GetArray().empty() ||
			encodedSpecies->GetArray().size() > 256 ) return false;
		m_species.clear();
		std::set<std::string> ids;
		std::size_t certificateWork = 0;
		bool foundPentacosane = false;
		for( const RISECBOR64::Value& encoded : encodedSpecies->GetArray() ) {
			FireThermochemistrySpecies species;
			std::string phase;
			const RISECBOR64::Value* formula = Required(
				encoded,"formula",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* molecularWeightEnvelope = Required(
				encoded,"molecular_weight_kg_per_kmol",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* formationEnthalpyEnvelope = Required(
				encoded,"formation_enthalpy_J_per_kmol_298p15K",RISECBOR64::Value::Map,error);
			if( !ReadText(encoded,"species_id",species.id,error) ||
				!ids.insert(species.id).second ||
				!ReadText(encoded,"phase",phase,error) ||
				(phase != "gas" && phase != "aerosol_solid") || !formula || formula->GetMap().empty() ||
				!molecularWeightEnvelope || !formationEnthalpyEnvelope ||
				!ReadEnvelope(encoded,"molecular_weight_kg_per_kmol",species.molecularWeightKGPerKMol,error) ||
				!ReadEnvelope(encoded,"formation_enthalpy_J_per_kmol_298p15K",species.formationEnthalpyJPerKMol,error) ||
				species.molecularWeightKGPerKMol <= 0.0 ) {
				return Fail(error,"fire-simulation thermochemistry species metadata is invalid");
			}
			for( const auto& element : formula->GetMap() ) {
				double count = 0.0;
				if( element.first.empty() || !ReadNumber(element.second,count,error) || count <= 0.0 ) {
					return Fail(error,"fire-simulation species formula is invalid");
				}
			}
			const RISECBOR64::Value* model = Required(encoded,"cp_hs_model",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* segments = model ? Required(
				*model,"segments",RISECBOR64::Value::Array,error) : 0;
			std::string modelKind;
			double modelMinimum = 0.0, modelMaximum = 0.0, modelReference = 0.0;
			if( !model || !segments || segments->GetArray().empty() ||
				segments->GetArray().size() > 64 ||
				!ReadText(*model,"kind",modelKind,error) ||
				modelKind != "nasa9_cp_with_continuous_integrated_hs_v1" ||
				!ReadDomain(*model,"temperature_domain_K",modelMinimum,modelMaximum,error) ||
				!ReadFloat(*model,"reference_temperature_K",modelReference,error) ||
				modelMinimum < 200.0 || modelMinimum > m_temperatureMinK ||
				modelMaximum != m_temperatureMaxK ||
				modelReference != m_referenceTemperatureK ||
				!ValidateTableMetadata(*model,error) ) {
				return Fail(error,"fire-simulation thermochemistry model is malformed or has an unsupported domain");
			}
			const RISECBOR64::Value* modelMetadata = model->Find("table_metadata");
			if( species.id == "C25H52,n-pentacosane" ) {
				RISECBOR64::Bytes canonicalSpecies;
				double carbon = 0.0, hydrogen = 0.0;
				const RISECBOR64::Value* carbonValue = formula->Find("C");
				const RISECBOR64::Value* hydrogenValue = formula->Find("H");
				if( !RISECBOR64::Encode(encoded,canonicalSpecies,error) ||
					RISECBOR64::SHA256Hex(canonicalSpecies) != kPentacosaneSpeciesSHA256 ||
					phase != "gas" || modelMinimum != 200.0 || modelMaximum != 5000.0 ||
					formula->GetMap().size() != 2 || !carbonValue || !hydrogenValue ||
					!ReadNumber(*carbonValue,carbon,error) || carbon != 25.0 ||
					!ReadNumber(*hydrogenValue,hydrogen,error) || hydrogen != 52.0 ||
					!HasUncertaintyKind(*molecularWeightEnvelope,"assumption_bound",error) ||
					!HasUncertaintyKind(*formationEnthalpyEnvelope,"assumption_bound",error) ||
					!modelMetadata || !HasUncertaintyKind(*modelMetadata,"assumption_bound",error) ||
					!ValidatePentacosaneCertificate(encoded,error) ) {
					return Fail(error,"fire-simulation pentacosane assumption record is invalid");
				}
				foundPentacosane = true;
			} else if( encoded.Find("assumption_bound_certificate") ) {
				return Fail(error,"fire-simulation assumption certificate is attached to the wrong species");
			}
			for( const RISECBOR64::Value& encodedSegment : segments->GetArray() ) {
				FireThermochemistrySegment segment = {};
				std::vector<double> coefficients;
				const RISECBOR64::Value* encodedCoefficients = Required(
					encodedSegment,"coefficients",RISECBOR64::Value::Array,error);
				if( !ReadFloat(encodedSegment,"temperature_min_K",segment.temperatureMinK,error) ||
					!ReadFloat(encodedSegment,"temperature_max_K",segment.temperatureMaxK,error) ||
					!ReadFloat(encodedSegment,"hs_offset_J_per_kg",segment.sensibleEnthalpyOffsetJPerKG,error) ||
					!ReadFloat(encodedSegment,"certified_cp_lower_J_per_kg_K",segment.certifiedCpLowerJPerKGK,error) ||
					!encodedCoefficients || !ReadFloatArray(*encodedCoefficients,coefficients,error) ||
					coefficients.size() != 9 || segment.temperatureMinK >= segment.temperatureMaxK ||
					segment.temperatureMinK < modelMinimum ||
					segment.temperatureMaxK > modelMaximum ||
					segment.certifiedCpLowerJPerKGK <= 0.0 ) {
					return Fail(error,"fire-simulation thermochemistry segment is invalid");
				}
				const std::size_t segmentWork = static_cast<std::size_t>(std::min(
					65536.0,std::max(1.0,std::ceil(segment.temperatureMaxK-
					segment.temperatureMinK))));
				if( certificateWork > 1000000-segmentWork ) {
					return Fail(error,"fire-simulation cp certificate work budget is exceeded");
				}
				certificateWork += segmentWork;
				for( std::size_t i=0; i<7; ++i ) segment.coefficients[i] = coefficients[i];
				const double verifiedLower = CertifiedCpLower(segment,species.molecularWeightKGPerKMol);
				const double tolerance = 128.0*std::numeric_limits<double>::epsilon()*
					std::max(1.0,std::fabs(verifiedLower));
				if( !std::isfinite(verifiedLower) ||
					segment.certifiedCpLowerJPerKGK > verifiedLower+tolerance ) {
					return Fail(error,"fire-simulation cp lower-bound certificate is false");
				}
				species.segments.push_back(segment);
			}
			if( species.segments.front().temperatureMinK != modelMinimum ||
				species.segments.back().temperatureMaxK != modelMaximum ) {
				return Fail(error,"fire-simulation thermochemistry species does not span its certified domain");
			}
			const double enthalpyScale =
				kUniversalGasConstantJPerKMolK/species.molecularWeightKGPerKMol;
			for( const FireThermochemistrySegment& segment : species.segments ) {
				const double hMinimum = enthalpyScale*CpAntiderivativeOverR(
					segment.coefficients,segment.temperatureMinK)+
					segment.sensibleEnthalpyOffsetJPerKG;
				const double hMaximum = enthalpyScale*CpAntiderivativeOverR(
					segment.coefficients,segment.temperatureMaxK)+
					segment.sensibleEnthalpyOffsetJPerKG;
				if( !std::isfinite(hMinimum) || !std::isfinite(hMaximum) ) {
					return Fail(error,"fire-simulation sensible enthalpy is non-finite at a certified endpoint");
				}
			}
			for( std::size_t i=1; i<species.segments.size(); ++i ) {
				const FireThermochemistrySegment& left = species.segments[i-1];
				const FireThermochemistrySegment& right = species.segments[i];
				if( left.temperatureMaxK != right.temperatureMinK ) {
					return Fail(error,"fire-simulation thermochemistry segment has a gap");
				}
				const double temperature = left.temperatureMaxK;
				const double hLeft = enthalpyScale*CpAntiderivativeOverR(left.coefficients,temperature)+
					left.sensibleEnthalpyOffsetJPerKG;
				const double hRight = enthalpyScale*CpAntiderivativeOverR(right.coefficients,temperature)+
					right.sensibleEnthalpyOffsetJPerKG;
				if( !std::isfinite(hLeft) || !std::isfinite(hRight) ||
					std::fabs(hLeft-hRight) > 1.0e-8*std::max(1.0,std::fabs(hLeft)) ) {
					return Fail(error,"fire-simulation sensible enthalpy is discontinuous");
				}
			}
			const FireThermochemistrySegment* referenceSegment = FindSegment(
				species,m_referenceTemperatureK);
			if( !referenceSegment ) return Fail(error,"fire-simulation reference segment is absent");
			const double referenceH = kUniversalGasConstantJPerKMolK/species.molecularWeightKGPerKMol*
				CpAntiderivativeOverR(referenceSegment->coefficients,m_referenceTemperatureK)+
				referenceSegment->sensibleEnthalpyOffsetJPerKG;
			if( !std::isfinite(referenceH) || std::fabs(referenceH) > 1.0e-8 ) {
				return Fail(error,"fire-simulation h_s(T_ref) is not zero");
			}
			m_species.push_back(species);
		}
		if( !foundPentacosane ) {
			return Fail(error,"fire-simulation pentacosane assumption record is missing");
		}
		return true;
	}

	bool FireSimulationThermochemistryRecord::LoadCanonicalRecord(
		const RISECBOR64::Bytes& bytes,
		std::string* error
		)
	{
		FireSimulationThermochemistryRecord candidate;
		RISECBOR64::Value decoded;
		if( !RISECBOR64::DecodeCanonical(bytes,decoded,error) ||
			!candidate.LoadSemanticRecord(decoded,error) ) {
			*this = FireSimulationThermochemistryRecord();
			return false;
		}
		candidate.m_recordBytes = bytes;
		candidate.m_recordId = RISECBOR64::SHA256Hex(bytes);
		candidate.m_valid = true;
		*this = candidate;
		return true;
	}

	const FireSimulationThermochemistryRecord& FireSimulationThermochemistryRecord::OpenSubsetV1()
	{
		static const FireSimulationThermochemistryRecord record =
			LoadEmbedded<FireSimulationThermochemistryRecord>(
				kFireSimThermochemistryOpenV1,kFireSimThermochemistryOpenV1Size,
				kFireSimThermochemistryOpenV1SHA256);
		return record;
	}

	const FireThermochemistrySpecies* FireSimulationThermochemistryRecord::FindSpecies(
		const char* id
		) const
	{
		if( !m_valid || !id ) return 0;
		for( const FireThermochemistrySpecies& species : m_species ) {
			if( species.id == id ) return &species;
		}
		return 0;
	}

	bool FireSimulationThermochemistryRecord::CpJPerKGK(
		const char* speciesId,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		const FireThermochemistrySpecies* species = FindSpecies(speciesId);
		const FireThermochemistrySegment* segment = species ? FindSegment(*species,temperatureK) : 0;
		if( !m_valid || !species ) return Fail(error,"unknown fire-simulation thermochemistry species");
		if( !segment ) return Fail(error,"fire-simulation thermochemistry lookup is out of domain");
		result = CpOverR(segment->coefficients,temperatureK)*
			kUniversalGasConstantJPerKMolK/species->molecularWeightKGPerKMol;
		return (std::isfinite(result) && result >= segment->certifiedCpLowerJPerKGK) ||
			Fail(error,"fire-simulation cp evaluation violated its certificate");
	}

	bool FireSimulationThermochemistryRecord::SensibleEnthalpyJPerKG(
		const char* speciesId,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		const FireThermochemistrySpecies* species = FindSpecies(speciesId);
		const FireThermochemistrySegment* segment = species ? FindSegment(*species,temperatureK) : 0;
		if( !m_valid || !species ) return Fail(error,"unknown fire-simulation thermochemistry species");
		if( !segment ) return Fail(error,"fire-simulation thermochemistry lookup is out of domain");
		result = kUniversalGasConstantJPerKMolK/species->molecularWeightKGPerKMol*
			CpAntiderivativeOverR(segment->coefficients,temperatureK)+
			segment->sensibleEnthalpyOffsetJPerKG;
		return std::isfinite(result) || Fail(error,"fire-simulation h_s evaluation is non-finite");
	}

	bool FireSimulationThermochemistryRecord::MixtureSensibleEnergyJPerM3(
		const std::vector<std::pair<std::string,double> >& massDensities,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		result = 0.0;
		double totalMass = 0.0;
		std::set<std::string> ids;
		for( const auto& entry : massDensities ) {
			const FireThermochemistrySpecies* species = FindSpecies(entry.first.c_str());
			if( !species || entry.second < 0.0 || !std::isfinite(entry.second) ||
				!ids.insert(entry.first).second ) {
				return Fail(error,"fire-simulation mixture mass densities are invalid");
			}
			if( entry.second == 0.0 ) continue;
			double sensibleEnthalpy = 0.0;
			if( !SensibleEnthalpyJPerKG(entry.first.c_str(),temperatureK,sensibleEnthalpy,error) ) {
				return false;
			}
			result += entry.second*sensibleEnthalpy;
			totalMass += entry.second;
			if( !std::isfinite(result) || !std::isfinite(totalMass) ) {
				return Fail(error,"fire-simulation mixture accumulation overflowed");
			}
		}
		return (totalMass > 0.0 && std::isfinite(result)) ||
			Fail(error,"fire-simulation mixture is empty or non-finite");
	}

	bool FireSimulationThermochemistryRecord::InvertMixtureTemperatureK(
		const std::vector<std::pair<std::string,double> >& massDensities,
		const double sensibleEnergy,
		double& result,
		std::string* error
		) const
	{
		double lower = 0.0;
		double upper = std::numeric_limits<double>::max();
		double positiveMass = 0.0;
		std::set<std::string> ids;
		for( const auto& entry : massDensities ) {
			const FireThermochemistrySpecies* species = FindSpecies(entry.first.c_str());
			if( !species || entry.second < 0.0 || !std::isfinite(entry.second) ||
				!ids.insert(entry.first).second ) {
				return Fail(error,"fire-simulation inversion composition is invalid");
			}
			if( entry.second == 0.0 ) continue;
			positiveMass += entry.second;
			lower = std::max(lower,species->segments.front().temperatureMinK);
			upper = std::min(upper,species->segments.back().temperatureMaxK);
		}
		double lowEnergy = 0.0, highEnergy = 0.0;
		if( !std::isfinite(sensibleEnergy) || !(positiveMass > 0.0) ||
			!std::isfinite(positiveMass) || !(lower < upper) ||
			!MixtureSensibleEnergyJPerM3(massDensities,lower,lowEnergy,error) ||
			!MixtureSensibleEnergyJPerM3(massDensities,upper,highEnergy,error) ) return false;
		if( sensibleEnergy < lowEnergy || sensibleEnergy > highEnergy ) {
			return Fail(error,"fire-simulation sensible energy is outside the certified inversion bracket");
		}
		for( unsigned int iteration=0; iteration<96; ++iteration ) {
			const double midpoint = 0.5*(lower+upper);
			if(midpoint==lower||midpoint==upper) { result=midpoint;return true; }
			double midpointEnergy = 0.0;
			if( !MixtureSensibleEnergyJPerM3(massDensities,midpoint,midpointEnergy,error) ) return false;
			if( midpointEnergy < sensibleEnergy ) lower = midpoint;
			else upper = midpoint;
		}
		result = 0.5*(lower+upper);
		return true;
	}

	// ==================================================================
	// FireSimulationTransportRecord: Wilke/WMS mixing and Vreman SGS
	// ==================================================================
	FireSimulationTransportRecord::FireSimulationTransportRecord() :
		m_valid(false), m_temperatureMinK(0.0), m_temperatureMaxK(0.0),
		m_turbulentPrandtl(0.0), m_turbulentSchmidt(0.0), m_vremanCv(0.0),
		m_vremanCnu(0.0), m_chemicalTimeS(0.0), m_criticalFlameTemperatureK(0.0),
		m_schemaVersion(0u), m_stateTemperatureMinK(0.0), m_stateTemperatureMaxK(0.0)
	{
	}

	bool FireSimulationTransportRecord::LoadSemanticRecord(
		const RISECBOR64::Value& record,
		std::string* error
		)
	{
		std::string kind, status, schema, version, viscosityMix, conductivityMix;
		std::string molecularDiffusivity, sgsDiffusivity, totalDiffusivity;
		std::string effectiveConductivity, effectiveViscosity, sharedDiffusivity, dnsSgs;
		std::string vremanAlpha, vremanBeta, vremanBBeta, vremanNuSgs;
		std::string vremanNonnegativeB, vremanZeroDenominator;
		std::string wallStress, wallHeatFlux, filterWidths;
		// Phase 3 V2 (schema_version 2): D_mol = mu_mol/(rho_tot*Sc) and
		// mu_eff = mu_mol + rho_tot*nu_sgs on total-mixture density, 111 knots on
		// [250, 3000] K (250/275 K from the pinned Cantera sidecar), clamped lookups.
		const RISECBOR64::Value* encodedSchema = record.Find("schema_version");
		const bool isV2 = encodedSchema &&
			encodedSchema->GetType() == RISECBOR64::Value::UnsignedInteger &&
			encodedSchema->GetIntegerArgument() == 2u;
		if( !ValidateSchemaHeader(record,error,isV2 ? 2u : 1u) ||
			!ReadText(record,"record_kind",kind,error) || kind != "fire_sim_transport_closure" ||
			!ReadText(record,"record_name",m_recordName,error) ||
			!ReadText(record,"version",version,error) ||
			!ReadText(record,"record_status",status,error) || status != "preview_only" ||
			!ReadText(record,"provenance_schema",schema,error) ||
			schema != "fire-optics-canonical-provenance-schema-v1" ||
			!ReadTextEnvelope(record,"viscosity_mixing_law",viscosityMix,error) ||
				viscosityMix != "wilke_v1" ||
			!ReadTextEnvelope(record,"conductivity_mixing_law",conductivityMix,error) ||
				conductivityMix != "wassiljewa_mason_saxena_v1" ||
			!ReadTextEnvelope(record,"molecular_diffusivity_relationship",molecularDiffusivity,error) ||
				molecularDiffusivity != (isV2 ? "D_mol=mu_mol/(rho_tot*Sc)" : "D_mol=k_mol/(rho_g*cp_g)") ||
			!ReadTextEnvelope(record,"sgs_diffusivity_relationship",sgsDiffusivity,error) ||
				sgsDiffusivity != "D_sgs=nu_sgs/Sc_t" ||
			!ReadTextEnvelope(record,"total_diffusivity_relationship",totalDiffusivity,error) ||
				totalDiffusivity != "D=D_mol+D_sgs" ||
			!ReadTextEnvelope(record,"effective_conductivity_relationship",effectiveConductivity,error) ||
				effectiveConductivity != "k_eff=k_mol+rho_g*cp_g*nu_sgs/Pr_t" ||
			!ReadTextEnvelope(record,"effective_viscosity_relationship",effectiveViscosity,error) ||
				effectiveViscosity != (isV2 ? "mu_eff=mu_mol+rho_tot*nu_sgs" : "mu_eff=mu_mol+rho_g*nu_sgs") ||
			!ReadTextEnvelope(record,"shared_diffusivity_rule",sharedDiffusivity,error) ||
				sharedDiffusivity != "same_D_for_every_J_j_and_J_Z" ||
			!ReadTextEnvelope(record,"dns_sgs_rule",dnsSgs,error) ||
				dnsSgs != "nu_sgs=0;D_sgs=0;retain_molecular_laws" ||
			!ReadTextEnvelope(record,"vreman_alpha_relationship",vremanAlpha,error) ||
				vremanAlpha != "alpha_ij=du_j/dx_i" ||
			!ReadTextEnvelope(record,"vreman_beta_relationship",vremanBeta,error) ||
				vremanBeta != "beta_ij=sum_m(Delta_m^2*alpha_mi*alpha_mj)" ||
			!ReadTextEnvelope(record,"vreman_B_beta_relationship",vremanBBeta,error) ||
				vremanBBeta != "B_beta=beta_11*beta_22-beta_12^2+beta_11*beta_33-beta_13^2+beta_22*beta_33-beta_23^2" ||
			!ReadTextEnvelope(record,"vreman_nu_sgs_relationship",vremanNuSgs,error) ||
				vremanNuSgs != "nu_sgs=C_v*sqrt(B_beta/sum_ij(alpha_ij^2))" ||
			!ReadTextEnvelope(record,"vreman_nonnegative_B_rule",vremanNonnegativeB,error) ||
				vremanNonnegativeB != "B_beta=max(0,raw_B_beta)" ||
			!ReadTextEnvelope(record,"vreman_zero_denominator_rule",vremanZeroDenominator,error) ||
				vremanZeroDenominator != "nu_sgs=0_when_sum_ij(alpha_ij^2)=0" ||
			!ReadTextEnvelope(record,"wall_stress",wallStress,error) ||
				wallStress != "resolved_molecular_no_slip" ||
			!ReadTextEnvelope(record,"wall_heat_flux",wallHeatFlux,error) ||
				wallHeatFlux != "adiabatic" ||
			!ReadTextEnvelope(record,"filter_widths",filterWidths,error) ||
				filterWidths != "directional_mac_cell_widths" ||
			!ReadDomain(record,"common_temperature_domain_K",m_temperatureMinK,m_temperatureMaxK,error) ||
			!ReadBlockers(record,m_predictiveBlockers,error) ) return false;
		if( version != (isV2 ? "2.0.0-preview.1" : "1.0.0-preview.1") ) {
			return Fail(error,"fire-simulation transport version is unsupported");
		}
		m_schemaVersion = isV2 ? 2u : 1u;
		m_stateTemperatureMinK = m_temperatureMinK;
		m_stateTemperatureMaxK = m_temperatureMaxK;
		m_lowTemperatureSidecarSHA256.clear();
		if( isV2 ) {
			std::string policy;
			if( m_temperatureMinK != 250.0 || m_temperatureMaxK != 3000.0 ||
				!ReadDomain(record,"state_temperature_domain_K",m_stateTemperatureMinK,
					m_stateTemperatureMaxK,error) ||
				m_stateTemperatureMinK != 250.0 || m_stateTemperatureMaxK != 5000.0 ||
				!ReadText(record,"lookup_temperature_policy",policy,error) ||
				policy != "clamp_to_transport_domain" ||
				!ValidateSHA256Text(record,"low_temperature_sidecar_sha256",error) ||
				!ReadText(record,"low_temperature_sidecar_sha256",
					m_lowTemperatureSidecarSHA256,error) ) {
				return Fail(error,"V2 transport domains or clamp policy are invalid");
			}
			// SHA-256 of the canonical CBOR of the committed sidecar
			// docs/data/source_pulls/fire_sim_v2_low_temp_transport_v1.json (the generator's
			// sha256(encode(sidecar)); tests/test_fire_simulation_record_generator_v2.py regenerates the .inc from it).
			if( m_lowTemperatureSidecarSHA256 !=
				"eec8ba6bdf973890b04309f3df7c9ecfea75fee5cdf56e1c9da3d11c4b280b06" ) {
				return Fail(error,"V2 transport low-temperature sidecar is not the committed sidecar");
			}
		}
		if( !ReadEnvelope(record,"turbulent_prandtl",m_turbulentPrandtl,error) ||
			!ReadEnvelope(record,"turbulent_schmidt",m_turbulentSchmidt,error) ||
			!ReadEnvelope(record,"vreman_Cv",m_vremanCv,error) ||
			!ReadEnvelope(record,"vreman_Cnu",m_vremanCnu,error) ||
			!ReadEnvelope(record,"tau_chem_s",m_chemicalTimeS,error) ||
			!ReadEnvelope(record,"critical_flame_temperature_K",m_criticalFlameTemperatureK,error) ||
			m_turbulentPrandtl <= 0.0 || m_turbulentSchmidt <= 0.0 || m_vremanCv <= 0.0 ||
			m_vremanCnu <= 0.0 || m_chemicalTimeS <= 0.0 ||
			m_criticalFlameTemperatureK <= 0.0 ) return false;
		const RISECBOR64::Value* encodedSpecies = Required(
			record,"species",RISECBOR64::Value::Array,error);
		if( !encodedSpecies || encodedSpecies->GetArray().empty() ) return false;
		m_species.clear();
		std::set<std::string> ids;
		for( const RISECBOR64::Value& encoded : encodedSpecies->GetArray() ) {
			FireTransportSpecies species;
			const RISECBOR64::Value* viscosity = Required(encoded,"viscosity_model",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* conductivity = Required(encoded,"conductivity_model",RISECBOR64::Value::Map,error);
			if( !ReadText(encoded,"species_id",species.id,error) || !ids.insert(species.id).second ||
				!viscosity || !conductivity ||
				!LoadCurve(*viscosity,1,species.viscosity,error,isV2 ? "clamp" : "reject") ||
				!LoadCurve(*conductivity,2,species.conductivity,error,isV2 ? "clamp" : "reject") ||
				species.viscosity.Wavelengths().front() != m_temperatureMinK ||
				species.viscosity.Wavelengths().back() != m_temperatureMaxK ||
				species.conductivity.Wavelengths() != species.viscosity.Wavelengths() ) {
				return Fail(error,"fire-simulation transport species is invalid");
			}
			if( isV2 ) {
				// Appendix A §4.2.1: 111 knots, 25 K apart, on [250, 3000] K (<= 128).
				const std::vector<double>& knots = species.viscosity.Wavelengths();
				if( knots.size() != 111u ) return Fail(error,"V2 transport species does not have 111 knots");
				for( std::size_t knot=0; knot<knots.size(); ++knot ) {
					if( knots[knot] != 250.0+25.0*static_cast<double>(knot) ) {
						return Fail(error,"V2 transport knots are not the 25 K lattice");
					}
				}
			}
			m_species.push_back(species);
		}
		return true;
	}

	bool FireSimulationTransportRecord::LoadCanonicalRecord(
		const RISECBOR64::Bytes& bytes,
		std::string* error,
		const FireRecordSchema schema
		)
	{
		FireSimulationTransportRecord candidate;
		RISECBOR64::Value decoded;
		if( !RISECBOR64::DecodeCanonical(bytes,decoded,error) ||
			!candidate.LoadSemanticRecord(decoded,error) ) {
			*this = FireSimulationTransportRecord();
			return false;
		}
		if( !SchemaAdmitted(schema,candidate.m_schemaVersion) ) {
			*this = FireSimulationTransportRecord();
			return Fail(error,candidate.m_schemaVersion == 2u ?
				"fire-simulation transport record is a Phase 3 V2 record; this reader admits V1 only" :
				"fire-simulation transport record is a V1 record; this reader admits V2 only");
		}
		candidate.m_recordBytes = bytes;
		candidate.m_recordId = RISECBOR64::SHA256Hex(bytes);
		candidate.m_valid = true;
		*this = candidate;
		return true;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenV1()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbedded<FireSimulationTransportRecord>(
				kFireSimTransportOpenV1,kFireSimTransportOpenV1Size,
				kFireSimTransportOpenV1SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenPropaneV1()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbedded<FireSimulationTransportRecord>(
				kFireSimTransportPropaneV1,kFireSimTransportPropaneV1Size,
				kFireSimTransportPropaneV1SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenWoodV1()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbedded<FireSimulationTransportRecord>(
				kFireSimTransportWoodV1,kFireSimTransportWoodV1Size,
				kFireSimTransportWoodV1SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenMethaneV2()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbeddedV2<FireSimulationTransportRecord>(
				kFireSimTransportMethaneV2,kFireSimTransportMethaneV2Size,
				kFireSimTransportMethaneV2SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenPropaneV2()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbeddedV2<FireSimulationTransportRecord>(
				kFireSimTransportPropaneV2,kFireSimTransportPropaneV2Size,
				kFireSimTransportPropaneV2SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::OpenWoodV2()
	{
		static const FireSimulationTransportRecord record =
			LoadEmbeddedV2<FireSimulationTransportRecord>(
				kFireSimTransportWoodV2,kFireSimTransportWoodV2Size,
				kFireSimTransportWoodV2SHA256);
		return record;
	}

	const FireSimulationTransportRecord& FireSimulationTransportRecord::ForFuel(
		const FireSimulationMethaneRecord& fuel )
	{
		if( fuel.IsValid() && fuel.SchemaVersion() == 2u ) {
			if( fuel.FuelId() == "methane" ) return OpenMethaneV2();
			if( fuel.FuelId() == "propane" ) return OpenPropaneV2();
			if( fuel.FuelId() == "wood" ) return OpenWoodV2();
		} else if( fuel.IsValid() ) {
			if( fuel.FuelId() == "methane" ) return OpenV1();
			if( fuel.FuelId() == "propane" ) return OpenPropaneV1();
			if( fuel.FuelId() == "wood" ) return OpenWoodV1();
		}
		static const FireSimulationTransportRecord invalid;
		return invalid;
	}

	const FireTransportSpecies* FireSimulationTransportRecord::FindSpecies(
		const char* id
		) const
	{
		if( !m_valid || !id ) return 0;
		for( const FireTransportSpecies& species : m_species ) {
			if( species.id == id ) return &species;
		}
		return 0;
	}

	bool FireSimulationTransportRecord::ViscosityPaS(
		const char* speciesId,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		const FireTransportSpecies* species = FindSpecies(speciesId);
		if( !m_valid || !species ) return Fail(error,"unknown fire-simulation transport species");
		const double lookupK = LookupTemperatureK(temperatureK);
		if( !species->viscosity.Contains(lookupK) ) {
			return Fail(error,"fire-simulation viscosity lookup is out of domain");
		}
		result = species->viscosity.Evaluate(lookupK);
		return (result > 0.0 && std::isfinite(result)) || Fail(error,"fire-simulation viscosity is invalid");
	}

	bool FireSimulationTransportRecord::ConductivityWPerMK(
		const char* speciesId,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		const FireTransportSpecies* species = FindSpecies(speciesId);
		if( !m_valid || !species ) return Fail(error,"unknown fire-simulation transport species");
		const double lookupK = LookupTemperatureK(temperatureK);
		if( !species->conductivity.Contains(lookupK) ) {
			return Fail(error,"fire-simulation conductivity lookup is out of domain");
		}
		result = species->conductivity.Evaluate(lookupK);
		return (result > 0.0 && std::isfinite(result)) || Fail(error,"fire-simulation conductivity is invalid");
	}

	namespace
	{
		template<typename Thermochemistry>
		bool MoleFractions(
			const std::vector<std::pair<std::string,double> >& massFractions,
			const Thermochemistry& thermochemistry,
			std::vector<std::string>& ids,
			std::vector<double>& molecularWeights,
			std::vector<double>& moleFractions,
			std::string* error
			)
		{
			if( !thermochemistry.IsValid() ) {
				return Fail(error,"fire-simulation transport requires valid thermochemistry");
			}
			double moleTotal = 0.0;
			std::set<std::string> unique;
			for( const auto& entry : massFractions ) {
				const FireThermochemistrySpecies* species = thermochemistry.FindSpecies(entry.first.c_str());
				if( !species || entry.second < 0.0 || !std::isfinite(entry.second) ||
					!unique.insert(entry.first).second ) {
					return Fail(error,"fire-simulation transport composition is invalid");
				}
				ids.push_back(entry.first);
				molecularWeights.push_back(species->molecularWeightKGPerKMol);
				moleFractions.push_back(entry.second/species->molecularWeightKGPerKMol);
				moleTotal += moleFractions.back();
			}
			if( moleTotal <= 0.0 ) return Fail(error,"fire-simulation transport composition is empty");
			for( double& fraction : moleFractions ) fraction /= moleTotal;
			return true;
		}

		double WilkePhi(
			const double propertyI,
			const double propertyJ,
			const double molecularWeightI,
			const double molecularWeightJ
			)
		{
			const double numerator = 1.0+std::sqrt(propertyI/propertyJ)*
				std::pow(molecularWeightJ/molecularWeightI,0.25);
			return numerator*numerator/std::sqrt(8.0*(1.0+molecularWeightI/molecularWeightJ));
		}
	}

	bool FireSimulationTransportRecord::MixtureViscosityPaS(
		const std::vector<std::pair<std::string,double> >& massFractions,
		const FireSimulationThermochemistryRecord& thermochemistry,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		std::vector<std::string> ids;
		std::vector<double> weights, x, values;
		if( !MoleFractions(massFractions,thermochemistry,ids,weights,x,error) ) return false;
		for( const std::string& id : ids ) {
			double value = 0.0;
			if( !ViscosityPaS(id.c_str(),temperatureK,value,error) ) return false;
			values.push_back(value);
		}
		result = 0.0;
		for( std::size_t i=0; i<x.size(); ++i ) {
			double denominator = 0.0;
			for( std::size_t j=0; j<x.size(); ++j ) {
				denominator += x[j]*WilkePhi(values[i],values[j],weights[i],weights[j]);
			}
			result += x[i]*values[i]/denominator;
		}
		return (result > 0.0 && std::isfinite(result)) || Fail(error,"fire-simulation Wilke mixture viscosity is invalid");
	}

	bool FireSimulationTransportRecord::MixtureViscosityPaS(
		const std::vector<std::pair<std::string,double> >& massFractions,
		const FireSimulationMethaneRecord& thermochemistry,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		std::vector<std::string> ids;
		std::vector<double> weights, x, values;
		if( !MoleFractions(massFractions,thermochemistry,ids,weights,x,error) ) return false;
		for( const std::string& id : ids ) {
			double value = 0.0;
			if( !ViscosityPaS(id.c_str(),temperatureK,value,error) ) return false;
			values.push_back(value);
		}
		result = 0.0;
		for( std::size_t i=0; i<x.size(); ++i ) {
			double denominator = 0.0;
			for( std::size_t j=0; j<x.size(); ++j ) {
				denominator += x[j]*WilkePhi(values[i],values[j],weights[i],weights[j]);
			}
			result += x[i]*values[i]/denominator;
		}
		return (result > 0.0 && std::isfinite(result)) ||
			Fail(error,"fire-simulation Wilke mixture viscosity is invalid");
	}

	bool FireSimulationTransportRecord::MixtureConductivityWPerMK(
		const std::vector<std::pair<std::string,double> >& massFractions,
		const FireSimulationThermochemistryRecord& thermochemistry,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		std::vector<std::string> ids;
		std::vector<double> weights, x, viscosity, conductivity;
		if( !MoleFractions(massFractions,thermochemistry,ids,weights,x,error) ) return false;
		for( const std::string& id : ids ) {
			double mu = 0.0, k = 0.0;
			if( !ViscosityPaS(id.c_str(),temperatureK,mu,error) ||
				!ConductivityWPerMK(id.c_str(),temperatureK,k,error) ) return false;
			viscosity.push_back(mu);
			conductivity.push_back(k);
		}
		result = 0.0;
		for( std::size_t i=0; i<x.size(); ++i ) {
			double denominator = 0.0;
			for( std::size_t j=0; j<x.size(); ++j ) {
				denominator += x[j]*WilkePhi(viscosity[i],viscosity[j],weights[i],weights[j]);
			}
			result += x[i]*conductivity[i]/denominator;
		}
		return (result > 0.0 && std::isfinite(result)) ||
			Fail(error,"fire-simulation WMS mixture conductivity is invalid");
	}

	bool FireSimulationTransportRecord::MixtureConductivityWPerMK(
		const std::vector<std::pair<std::string,double> >& massFractions,
		const FireSimulationMethaneRecord& thermochemistry,
		const double temperatureK,
		double& result,
		std::string* error
		) const
	{
		std::vector<std::string> ids;
		std::vector<double> weights, x, viscosity, conductivity;
		if( !MoleFractions(massFractions,thermochemistry,ids,weights,x,error) ) return false;
		for( const std::string& id : ids ) {
			double mu = 0.0, k = 0.0;
			if( !ViscosityPaS(id.c_str(),temperatureK,mu,error) ||
				!ConductivityWPerMK(id.c_str(),temperatureK,k,error) ) return false;
			viscosity.push_back(mu);
			conductivity.push_back(k);
		}
		result = 0.0;
		for( std::size_t i=0; i<x.size(); ++i ) {
			double denominator = 0.0;
			for( std::size_t j=0; j<x.size(); ++j ) {
				denominator += x[j]*WilkePhi(viscosity[i],viscosity[j],weights[i],weights[j]);
			}
			result += x[i]*conductivity[i]/denominator;
		}
		return (result > 0.0 && std::isfinite(result)) ||
			Fail(error,"fire-simulation WMS mixture conductivity is invalid");
	}

	bool FireSimulationTransportRecord::MixturePropertiesBySpeciesOrder(
		const double* massFractions, const std::size_t count,
		const FireSimulationMethaneRecord& thermochemistry,
		const double temperatureK, double& viscosityPaS,
		double& conductivityWPerMK, std::string* error ) const
	{
		static const std::size_t maximumSpecies=16u;
		if(!m_valid||!massFractions||!thermochemistry.IsValid()||count==0u||
			count>maximumSpecies||count>thermochemistry.SpeciesOrder().size()||
			!std::isfinite(temperatureK)) return Fail(error,
				"fire-simulation ordered transport composition is invalid");
		double weights[maximumSpecies],x[maximumSpecies],viscosity[maximumSpecies],
			conductivity[maximumSpecies];
		double moleTotal=0.0;
		const double lookupK=LookupTemperatureK(temperatureK);
		for(std::size_t index=0;index<count;++index) {
			const std::string& id=thermochemistry.SpeciesOrder()[index];
			const FireThermochemistrySpecies* thermoSpecies=thermochemistry.FindSpecies(id.c_str());
			const FireTransportSpecies* transportSpecies=FindSpecies(id.c_str());
			if(!thermoSpecies||!transportSpecies||massFractions[index]<0.0||
				!std::isfinite(massFractions[index])||
				!transportSpecies->viscosity.Contains(lookupK)||
				!transportSpecies->conductivity.Contains(lookupK)) return Fail(error,
					"fire-simulation ordered transport composition is invalid");
			weights[index]=thermoSpecies->molecularWeightKGPerKMol;
			x[index]=massFractions[index]/weights[index];moleTotal+=x[index];
			viscosity[index]=transportSpecies->viscosity.Evaluate(lookupK);
			conductivity[index]=transportSpecies->conductivity.Evaluate(lookupK);
			if(!(viscosity[index]>0.0)||!std::isfinite(viscosity[index])||
				!(conductivity[index]>0.0)||!std::isfinite(conductivity[index]))
				return Fail(error,"fire-simulation ordered species property is invalid");
		}
		if(!(moleTotal>0.0)||!std::isfinite(moleTotal))return Fail(error,
			"fire-simulation ordered transport composition is empty");
		for(std::size_t index=0;index<count;++index)x[index]/=moleTotal;
		viscosityPaS=0.0;conductivityWPerMK=0.0;
		for(std::size_t i=0;i<count;++i) {
			double denominator=0.0;
			for(std::size_t j=0;j<count;++j)denominator+=x[j]*WilkePhi(
				viscosity[i],viscosity[j],weights[i],weights[j]);
			viscosityPaS+=x[i]*viscosity[i]/denominator;
			conductivityWPerMK+=x[i]*conductivity[i]/denominator;
		}
		return (viscosityPaS>0.0&&std::isfinite(viscosityPaS)&&
			conductivityWPerMK>0.0&&std::isfinite(conductivityWPerMK))||Fail(error,
				"fire-simulation ordered mixture property is invalid");
	}

	bool FireSimulationTransportRecord::VremanEddyViscosityM2PerS(
		const double velocityGradientPerS[3][3],
		const double directionalWidthsM[3],
		double& result,
		std::string* error
		) const
	{
		if( !m_valid || !velocityGradientPerS || !directionalWidthsM ) {
			return Fail(error,"fire-simulation Vreman inputs require a valid record");
		}
		double alphaSquared = 0.0;
		double beta[3][3] = {};
		for( unsigned int i=0; i<3; ++i ) {
			for( unsigned int j=0; j<3; ++j ) {
				const double alpha = velocityGradientPerS[i][j];
				if( !std::isfinite(alpha) ) {
					return Fail(error,"fire-simulation Vreman velocity gradient is invalid");
				}
				alphaSquared += alpha*alpha;
			}
		}
		for( unsigned int m=0; m<3; ++m ) {
			if( !(directionalWidthsM[m] > 0.0) || !std::isfinite(directionalWidthsM[m]) ) {
				return Fail(error,"fire-simulation Vreman filter width is invalid");
			}
			const double widthSquared = directionalWidthsM[m]*directionalWidthsM[m];
			if( !std::isfinite(widthSquared) ) {
				return Fail(error,"fire-simulation Vreman filter width overflowed");
			}
			for( unsigned int i=0; i<3; ++i ) {
				for( unsigned int j=0; j<3; ++j ) {
					beta[i][j] += widthSquared*
						velocityGradientPerS[m][i]*velocityGradientPerS[m][j];
				}
			}
		}
		if( !std::isfinite(alphaSquared) ) {
			return Fail(error,"fire-simulation Vreman gradient norm overflowed");
		}
		for( unsigned int i=0; i<3; ++i ) {
			for( unsigned int j=0; j<3; ++j ) {
				if( !std::isfinite(beta[i][j]) ) {
					return Fail(error,"fire-simulation Vreman beta tensor overflowed");
				}
			}
		}
		if( alphaSquared == 0.0 ) {
			result = 0.0;
			return true;
		}
		const double rawBBeta =
			beta[0][0]*beta[1][1]-beta[0][1]*beta[0][1]+
			beta[0][0]*beta[2][2]-beta[0][2]*beta[0][2]+
			beta[1][1]*beta[2][2]-beta[1][2]*beta[1][2];
		if( !std::isfinite(rawBBeta) ) {
			return Fail(error,"fire-simulation Vreman B_beta overflowed");
		}
		const double bBeta = std::max(0.0,rawBBeta);
		result = m_vremanCv*std::sqrt(bBeta/alphaSquared);
		return (result >= 0.0 && std::isfinite(result)) ||
			Fail(error,"fire-simulation Vreman eddy viscosity is invalid");
	}

	bool FireSimulationTransportRecord::EffectiveTransport(
		const double molecularViscosityPaS,
		const double molecularConductivityWPerMK,
		const double gasDensityKGPerM3,
		const double gasCpJPerKGK,
		const double eddyViscosityM2PerS,
		const bool dns,
		double& molecularDiffusivityM2PerS,
		double& sgsDiffusivityM2PerS,
		double& totalDiffusivityM2PerS,
		double& effectiveViscosityPaS,
		double& effectiveConductivityWPerMK,
		std::string* error
		) const
	{
		if( !m_valid || !(molecularViscosityPaS > 0.0) ||
			!(molecularConductivityWPerMK > 0.0) ||
			!(gasDensityKGPerM3 > 0.0) || !(gasCpJPerKGK > 0.0) ||
			eddyViscosityM2PerS < 0.0 ||
			!std::isfinite(molecularViscosityPaS) ||
			!std::isfinite(molecularConductivityWPerMK) ||
			!std::isfinite(gasDensityKGPerM3) || !std::isfinite(gasCpJPerKGK) ||
			!std::isfinite(eddyViscosityM2PerS) ) {
			return Fail(error,"fire-simulation effective-transport inputs are invalid");
		}
		const double activeEddyViscosity = dns ? 0.0 : eddyViscosityM2PerS;
		const double volumetricHeatCapacity = gasDensityKGPerM3*gasCpJPerKGK;
		molecularDiffusivityM2PerS = molecularConductivityWPerMK/volumetricHeatCapacity;
		sgsDiffusivityM2PerS = activeEddyViscosity/m_turbulentSchmidt;
		totalDiffusivityM2PerS = molecularDiffusivityM2PerS+sgsDiffusivityM2PerS;
		effectiveViscosityPaS = molecularViscosityPaS+
			gasDensityKGPerM3*activeEddyViscosity;
		effectiveConductivityWPerMK = molecularConductivityWPerMK+
			volumetricHeatCapacity*activeEddyViscosity/m_turbulentPrandtl;
		return (molecularDiffusivityM2PerS > 0.0 && sgsDiffusivityM2PerS >= 0.0 &&
			totalDiffusivityM2PerS > 0.0 && effectiveViscosityPaS > 0.0 &&
			effectiveConductivityWPerMK > 0.0 &&
			std::isfinite(molecularDiffusivityM2PerS) &&
			std::isfinite(sgsDiffusivityM2PerS) &&
			std::isfinite(totalDiffusivityM2PerS) &&
			std::isfinite(effectiveViscosityPaS) &&
			std::isfinite(effectiveConductivityWPerMK)) ||
			Fail(error,"fire-simulation effective transport overflowed");
	}

	// ==================================================================
	// FireSimulationGasOpacityRecord: HITEMP CO2/H2O bicubic Planck mean
	// ==================================================================
	FireSimulationGasOpacityRecord::FireSimulationGasOpacityRecord() :
		m_valid(false), m_temperatureMinK(0.0), m_temperatureMaxK(0.0)
	{
	}

	bool FireSimulationGasOpacityRecord::LoadSemanticRecord(
		const RISECBOR64::Value& record,
		std::string* error
		)
	{
		std::string kind, version, status, schema, policy, semantics, composition,
			pressure, overlap;
		const RISECBOR64::Value* rawCommitted = Required(
			record,"raw_hitemp_line_bytes_committed",RISECBOR64::Value::Boolean,error);
		if( !ValidateSchemaHeader(record,error) ||
			!ReadText(record,"record_kind",kind,error) || kind != "fire_sim_gas_opacity" ||
			!ReadText(record,"record_name",m_recordName,error) ||
			!ReadText(record,"version",version,error) || version != "1.0.0" ||
			!ReadText(record,"record_status",status,error) || status != "predictive_qualified" ||
			!ReadText(record,"provenance_schema",schema,error) ||
				schema != "fire-optics-canonical-provenance-schema-v1" ||
			!ReadText(record,"out_of_domain_policy",policy,error) || policy != "reject" ||
			!ReadText(record,"quantity_semantics",semantics,error) ||
			!ReadText(record,"composition_basis",composition,error) ||
			!ReadText(record,"pressure_convention",pressure,error) ||
			!ReadText(record,"band_overlap_rule",overlap,error) || !rawCommitted ||
			rawCommitted->GetBoolean() ) {
			return Fail(error,"fire gas-opacity record header or byte-boundary policy is invalid");
		}
		const RISECBOR64::Value* encodedSpecies = Required(
			record,"species",RISECBOR64::Value::Array,error);
		if( !encodedSpecies || encodedSpecies->GetArray().size() != 2 ) {
			return Fail(error,"fire gas-opacity species inventory is invalid");
		}
		m_species.clear();
		m_temperatureMinK = 300.0;
		m_temperatureMaxK = 2500.0;
		const char* expectedIds[2] = {"H2O","CO2"};
		for( std::size_t speciesIndex=0; speciesIndex<2; ++speciesIndex ) {
			const RISECBOR64::Value& encoded = encodedSpecies->GetArray()[speciesIndex];
			FireGasOpacitySpecies species;
			std::string quantity, applicability;
			double domainMinimum = 0.0, domainMaximum = 0.0;
			const RISECBOR64::Value* uncertainty = Required(
				encoded,"uncertainty",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* provenance = Required(
				encoded,"provenance",RISECBOR64::Value::Map,error);
			const RISECBOR64::Value* interpolation = Required(
				encoded,"interpolation",RISECBOR64::Value::Map,error);
			if( !ReadText(encoded,"species_id",species.id,error) ||
				species.id != expectedIds[speciesIndex] ||
				!ReadText(encoded,"quantity",quantity,error) ||
				quantity != "planck_mean_cross_section_m2_per_molecule" ||
				!ReadDomain(encoded,"temperature_domain_K",domainMinimum,domainMaximum,error) ||
				domainMinimum != m_temperatureMinK || domainMaximum != m_temperatureMaxK ||
				!uncertainty || !ValidateUncertainty(*uncertainty,error) ||
				!provenance || !ValidateProvenance(*provenance,error) ||
				!ReadText(encoded,"applicability",applicability,error) ||
				applicability != "optically_thin_planck_mean_cooling_only" || !interpolation ) {
				return Fail(error,"fire gas-opacity species metadata is invalid");
			}
			const RISECBOR64::Value* gasAxis = Required(
				encoded,"gas_temperature_axis_K",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* radiationAxis = Required(
				encoded,"radiation_temperature_axis_K",RISECBOR64::Value::Array,error);
			if( !gasAxis || !radiationAxis ||
				!ReadFloatArray(*gasAxis,species.gasTemperatureAxisK,error) ||
				!ReadFloatArray(*radiationAxis,species.radiationTemperatureAxisK,error) ||
				species.gasTemperatureAxisK.size() != 45 ||
				species.radiationTemperatureAxisK != species.gasTemperatureAxisK ) {
				return Fail(error,"fire gas-opacity temperature axes are invalid");
			}
			for( std::size_t i=0; i<45; ++i ) {
				if( species.gasTemperatureAxisK[i] != 300.0+50.0*static_cast<double>(i) ) {
					return Fail(error,"fire gas-opacity temperature lattice is unsupported");
				}
			}
			std::string interpolationKind, interiorPolicy, derivativeSource;
			if( !ReadText(*interpolation,"kind",interpolationKind,error) ||
				interpolationKind != "tensor_bicubic_hermite_c1_analytic_basis_derivatives_v1" ||
				!ReadText(*interpolation,"interior_state_policy",interiorPolicy,error) ||
				interiorPolicy != "evaluate_c1_bicubic_never_reject_interior" ||
				!ReadText(*interpolation,"derivative_source",derivativeSource,error) ) {
				return Fail(error,"fire gas-opacity interpolation policy is unsupported");
			}
			const RISECBOR64::Value* encodedNodes = Required(
				*interpolation,"nodes_row_major",RISECBOR64::Value::Array,error);
			const RISECBOR64::Value* encodedBounds = Required(
				*interpolation,"cell_partial_derivative_enclosures_row_major",
				RISECBOR64::Value::Array,error);
			if( !encodedNodes || encodedNodes->GetArray().size() != 45*45 ||
				!encodedBounds || encodedBounds->GetArray().size() != 44*44 ) {
				return Fail(error,"fire gas-opacity node or certificate count is invalid");
			}
			std::vector<std::vector<double> > nodes;
			nodes.reserve(45*45);
			for( const RISECBOR64::Value& node : encodedNodes->GetArray() ) {
				std::vector<double> fields;
				if( !ReadFloatArray(node,fields,error) || fields.size() != 4 || fields[0] <= 0.0 ) {
					return Fail(error,"fire gas-opacity interpolation node is invalid");
				}
				nodes.push_back(fields);
			}
			for( std::size_t gas=0; gas<44; ++gas ) {
				for( std::size_t radiation=0; radiation<44; ++radiation ) {
					double corners[2][2][4] = {};
					for( std::size_t dx=0; dx<2; ++dx ) {
						for( std::size_t dy=0; dy<2; ++dy ) {
							const std::vector<double>& node = nodes[(gas+dx)*45+radiation+dy];
							for( std::size_t field=0; field<4; ++field ) corners[dx][dy][field] = node[field];
						}
					}
					FireGasOpacityCell cell = {};
					BicubicCoefficients(corners,50.0,50.0,cell.coefficients);
					double verifiedGasMinimum, verifiedGasMaximum;
					double verifiedRadiationMinimum, verifiedRadiationMaximum;
					BicubicDerivativeBounds(cell.coefficients,50.0,true,
						verifiedGasMinimum,verifiedGasMaximum);
					BicubicDerivativeBounds(cell.coefficients,50.0,false,
						verifiedRadiationMinimum,verifiedRadiationMaximum);
					std::vector<double> bounds;
					const std::size_t cellIndex = gas*44+radiation;
					if( !ReadFloatArray(encodedBounds->GetArray()[cellIndex],bounds,error) ||
						bounds.size() != 4 || bounds[0] > bounds[1] || bounds[2] > bounds[3] ) {
						return Fail(error,"fire gas-opacity derivative enclosure is malformed");
					}
					const double scale = std::max({1.0e-300,std::fabs(verifiedGasMinimum),
						std::fabs(verifiedGasMaximum),std::fabs(verifiedRadiationMinimum),
						std::fabs(verifiedRadiationMaximum)});
					const double tolerance = 512.0*std::numeric_limits<double>::epsilon()*scale;
					if( bounds[0] > verifiedGasMinimum+tolerance ||
						bounds[1] < verifiedGasMaximum-tolerance ||
						bounds[2] > verifiedRadiationMinimum+tolerance ||
						bounds[3] < verifiedRadiationMaximum-tolerance ) {
						return Fail(error,"fire gas-opacity derivative enclosure is false");
					}
					cell.gasDerivativeMinimum = bounds[0];
					cell.gasDerivativeMaximum = bounds[1];
					cell.radiationDerivativeMinimum = bounds[2];
					cell.radiationDerivativeMaximum = bounds[3];
					species.cells.push_back(cell);
				}
			}
			m_species.push_back(species);
		}
		return true;
	}

	bool FireSimulationGasOpacityRecord::LoadCanonicalRecord(
		const RISECBOR64::Bytes& bytes,
		std::string* error
		)
	{
		FireSimulationGasOpacityRecord candidate;
		RISECBOR64::Value record;
		if( !RISECBOR64::DecodeCanonical(bytes,record,error) ||
			!candidate.LoadSemanticRecord(record,error) ) {
			*this = FireSimulationGasOpacityRecord();
			return false;
		}
		candidate.m_recordId = RISECBOR64::SHA256Hex(bytes);
		if( candidate.m_recordId != kFireGasOpacityHITEMPPlanckMeanV1SHA256 ) {
			*this = FireSimulationGasOpacityRecord();
			return Fail(error,"fire gas-opacity V1 bytes do not match the adopted record identity");
		}
		candidate.m_recordBytes = bytes;
		candidate.m_valid = true;
		*this = candidate;
		return true;
	}

	const FireSimulationGasOpacityRecord&
	FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1()
	{
		static const FireSimulationGasOpacityRecord record = LoadEmbedded<FireSimulationGasOpacityRecord>(
			kFireGasOpacityHITEMPPlanckMeanV1,kFireGasOpacityHITEMPPlanckMeanV1Size,
			kFireGasOpacityHITEMPPlanckMeanV1SHA256);
		return record;
	}

	const FireGasOpacitySpecies* FireSimulationGasOpacityRecord::FindSpecies(
		const char* id
		) const
	{
		if( !m_valid || !id ) return 0;
		for( const FireGasOpacitySpecies& species : m_species ) {
			if( species.id == id ) return &species;
		}
		return 0;
	}

	bool FireSimulationGasOpacityRecord::PlanckMeanCrossSectionM2PerMolecule(
		const char* speciesId,
		const double gasTemperatureK,
		const double radiationTemperatureK,
		double& result,
		double& gasTemperatureDerivative,
		double& radiationTemperatureDerivative,
		std::string* error
		) const
	{
		const FireGasOpacitySpecies* species = FindSpecies(speciesId);
		if( !species || !std::isfinite(gasTemperatureK) ||
			!std::isfinite(radiationTemperatureK) ||
			gasTemperatureK < m_temperatureMinK || gasTemperatureK > m_temperatureMaxK ||
			radiationTemperatureK < m_temperatureMinK ||
			radiationTemperatureK > m_temperatureMaxK ) {
			return Fail(error,"fire gas-opacity lookup is invalid or out of domain");
		}
		const std::size_t gas = OpacityCellIndex(species->gasTemperatureAxisK,gasTemperatureK);
		const std::size_t radiation = OpacityCellIndex(
			species->radiationTemperatureAxisK,radiationTemperatureK);
		const FireGasOpacityCell& cell = species->cells[gas*44+radiation];
		const double u = (gasTemperatureK-species->gasTemperatureAxisK[gas])/50.0;
		const double v = (radiationTemperatureK-species->radiationTemperatureAxisK[radiation])/50.0;
		double powersU[4] = {1.0,u,u*u,u*u*u};
		double powersV[4] = {1.0,v,v*v,v*v*v};
		result = gasTemperatureDerivative = radiationTemperatureDerivative = 0.0;
		for( unsigned int i=0; i<4; ++i ) {
			for( unsigned int j=0; j<4; ++j ) {
				result += cell.coefficients[i][j]*powersU[i]*powersV[j];
				if( i ) gasTemperatureDerivative +=
					i*cell.coefficients[i][j]*powersU[i-1]*powersV[j]/50.0;
				if( j ) radiationTemperatureDerivative +=
					j*cell.coefficients[i][j]*powersU[i]*powersV[j-1]/50.0;
			}
		}
		return (result > 0.0 && std::isfinite(result) &&
			std::isfinite(gasTemperatureDerivative) &&
			std::isfinite(radiationTemperatureDerivative)) ||
			Fail(error,"fire gas-opacity interpolation produced a non-finite value");
	}

	bool FireSimulationGasOpacityRecord::PlanckMeanDerivativeEnclosure(
		const char* speciesId,
		const double gasTemperatureMinimumK,
		const double gasTemperatureMaximumK,
		const double radiationTemperatureMinimumK,
		const double radiationTemperatureMaximumK,
		double& gasDerivativeMinimum,
		double& gasDerivativeMaximum,
		double& radiationDerivativeMinimum,
		double& radiationDerivativeMaximum,
		std::string* error
		) const
	{
		const FireGasOpacitySpecies* species = FindSpecies(speciesId);
		if( !species || !std::isfinite(gasTemperatureMinimumK) ||
			!std::isfinite(gasTemperatureMaximumK) ||
			!std::isfinite(radiationTemperatureMinimumK) ||
			!std::isfinite(radiationTemperatureMaximumK) ||
			gasTemperatureMinimumK > gasTemperatureMaximumK ||
			radiationTemperatureMinimumK > radiationTemperatureMaximumK ||
			gasTemperatureMinimumK < m_temperatureMinK ||
			gasTemperatureMaximumK > m_temperatureMaxK ||
			radiationTemperatureMinimumK < m_temperatureMinK ||
			radiationTemperatureMaximumK > m_temperatureMaxK ) {
			return Fail(error,"fire gas-opacity enclosure rectangle is invalid or out of domain");
		}
		const std::size_t gasFirst = OpacityCellIndex(
			species->gasTemperatureAxisK,gasTemperatureMinimumK);
		const std::size_t gasLast = OpacityCellIndex(
			species->gasTemperatureAxisK,gasTemperatureMaximumK);
		const std::size_t radiationFirst = OpacityCellIndex(
			species->radiationTemperatureAxisK,radiationTemperatureMinimumK);
		const std::size_t radiationLast = OpacityCellIndex(
			species->radiationTemperatureAxisK,radiationTemperatureMaximumK);
		gasDerivativeMinimum = radiationDerivativeMinimum =
			std::numeric_limits<double>::max();
		gasDerivativeMaximum = radiationDerivativeMaximum =
			-std::numeric_limits<double>::max();
		for( std::size_t gas=gasFirst; gas<=gasLast; ++gas ) {
			for( std::size_t radiation=radiationFirst; radiation<=radiationLast; ++radiation ) {
				const FireGasOpacityCell& cell = species->cells[gas*44+radiation];
				gasDerivativeMinimum = std::min(gasDerivativeMinimum,cell.gasDerivativeMinimum);
				gasDerivativeMaximum = std::max(gasDerivativeMaximum,cell.gasDerivativeMaximum);
				radiationDerivativeMinimum = std::min(
					radiationDerivativeMinimum,cell.radiationDerivativeMinimum);
				radiationDerivativeMaximum = std::max(
					radiationDerivativeMaximum,cell.radiationDerivativeMaximum);
			}
		}
		return (std::isfinite(gasDerivativeMinimum) && std::isfinite(gasDerivativeMaximum) &&
			std::isfinite(radiationDerivativeMinimum) &&
			std::isfinite(radiationDerivativeMaximum)) ||
			Fail(error,"fire gas-opacity derivative enclosure is non-finite");
	}
}
