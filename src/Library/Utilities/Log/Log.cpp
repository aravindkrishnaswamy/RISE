//////////////////////////////////////////////////////////////////////
//
//  Log.cpp - Implementation of the Log class
//
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: January 13, 2002
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "Log.h"
#include <stdarg.h>
#include <cstdio>
#include <cstring>
#include <cctype>

#include "StreamPrinter.h"
#include <fstream>

using namespace RISE;
using namespace RISE::Implementation;

//#define LOG_MEMORY_ALLOCS_FREES
//#define LOG_TRACK_MEMORY

Log::Log( ) : 
  memTracker( 0 )
{
#ifdef LOG_TRACK_MEMORY
	memTracker = new MemoryTracker();
#endif
}

Log::~Log( )
{
	RemoveAllPrinters();

	if( memTracker ) {
		delete memTracker;
		memTracker = 0;
	}
}

void Log::AddPrinter( ILogPrinter* pPrinter )
{
	mutexPrinters.lock();

	if( pPrinter ) {
		pPrinter->addref();
		printersList.push_back( pPrinter );
	}

	mutexPrinters.unlock();
}

void Log::RemoveAllPrinters( )
{
	mutexPrinters.lock();

	PrintersList::iterator		i;
	for( i=printersList.begin(); i!=printersList.end(); ) {
		ILogPrinter* pPrinter = *i;
		printersList.erase( i );
		safe_release( pPrinter );
	}
	printersList.clear();

	mutexPrinters.unlock();
}

void Log::Print( LOG_ENUM eType, const char * szMessage ) const
{
	// Construct a LogEvent and pass it to all the printers
	LogEvent		le{};
	std::snprintf( le.szMessage, sizeof(le.szMessage), "%s", szMessage );
	le.eType = eType;
	ScopedLogCapture::Note( eType, le.szMessage );

	// Hold mutexPrinters across the iteration: AddPrinter /
	// RemoveAllPrinters both lock it, so concurrent mutation
	// would otherwise tear iterators (a freed std::list node
	// dereferenced as ILogPrinter* dispatches through a garbage
	// vtable, which can scribble random memory and trip stack
	// canaries downstream).
	mutexPrinters.lock();
	PrintersList::const_iterator		i, e;
	for( i=printersList.begin(), e=printersList.end(); i!=e; i++ ) {
		(*i)->Print( le );
	}
	mutexPrinters.unlock();
}

void Log::PrintEx( LOG_ENUM eType, const char * szFormat, ... ) const
{
	// Construct a LogEvent and pass it to all the printers
	va_list			list;
	LogEvent		le{};

	va_start( list, szFormat );
	std::vsnprintf( le.szMessage, sizeof(le.szMessage), szFormat, list );
	va_end(list);
	le.szMessage[sizeof(le.szMessage)-1] = '\0';
	le.eType = eType;
	ScopedLogCapture::Note( eType, le.szMessage );

	// See Print() above for why the iteration is locked.
	mutexPrinters.lock();
	PrintersList::const_iterator		i, e;
	for( i=printersList.begin(), e=printersList.end(); i!=e; i++ ) {
		(*i)->Print( le );
	}
	mutexPrinters.unlock();
}

void Log::FlushPrinters()
{
	mutexPrinters.lock();
	PrintersList::const_iterator		i, e;
	for( i=printersList.begin(), e=printersList.end(); i!=e; i++ ) {
		(*i)->Flush( );
	}
	mutexPrinters.unlock();
}

//
// Utilities for tracing memory allocation / deletion, helps track memory leaks
//
void Log::PrintNew( const void * ptr, const char * szFile, const int nLine, const char * szMessage  ) const
{
#ifdef LOG_MEMORY_ALLOCS_FREES
	PrintEx( eLog_Info, "Allocated memory for \"%s\", [%s] at line:%d, ptr = 0x%x", szMessage, szFile, nLine, (unsigned int)ptr );
#endif

#ifdef	LOG_TRACK_MEMORY
	if( memTracker && ptr ) {
		memTracker->NewAllocation( ptr, szFile, nLine, szMessage );
	}
#endif
}

void Log::PrintDelete( const void * ptr, const char * szFile, const int nLine ) const
{
#ifdef LOG_MEMORY_ALLOCS_FREES
	PrintEx( eLog_Info, "Freed memory,\t [%s]\t\t at line:%d, ptr = 0x%x", szFile, nLine, (unsigned int)ptr );
#endif

#ifdef	LOG_TRACK_MEMORY
	if( memTracker && ptr ) {
		memTracker->FreeAllocation( ptr, szFile, nLine );
	}
#endif
}

void Log::PrintNew( const IReference* ptr, const char * szFile, const int nLine, const char * szMessage ) const
{
	PrintNew( (const void*)ptr, szFile, nLine, szMessage );
}

void Log::PrintDelete( const IReference* ptr, const char * szFile, const int nLine ) const
{
	PrintDelete( (const void*)ptr, szFile, nLine );
}


namespace RISE
{
	static thread_local ScopedLogCapture* tLogCapture = 0;

	ScopedLogCapture::ScopedLogCapture() : mOuter( tLogCapture ) { tLogCapture = this; }
	ScopedLogCapture::~ScopedLogCapture() { tLogCapture = mOuter; }

	void ScopedLogCapture::Note( LOG_ENUM eType, const char* szMessage )
	{
		const std::size_t kMaxLines = 4096;   // a runaway scene must not grow this without end
		if( tLogCapture && ( eType & eLog_Serious ) && tLogCapture->mLines.size() < kMaxLines )
			tLogCapture->mLines.push_back( szMessage );
	}

	bool ScopedLogCapture::Active() { return tLogCapture != 0; }

	std::size_t ScopedLogCapture::Mark() { return tLogCapture ? tLogCapture->mLines.size() : 0; }

	std::string ScopedLogCapture::ReasonSince( std::size_t mark )
	{
		if( !tLogCapture ) return std::string();
		const std::vector<std::string>& lines = tLogCapture->mLines;
		std::string out;
		std::size_t taken = 0;
		for( std::size_t i = mark; i < lines.size() && taken < 2; ++i ) {
			std::string t = lines[i];
			// Drop leading `Word::Word:: ` (and a lone trailing colon pair) -- code names, not a reason.
			for( ;; ) {
				std::size_t k = 0;
				while( k < t.size() && ( isalnum( static_cast<unsigned char>( t[k] ) ) || t[k] == '_' ) ) ++k;
				if( k == 0 || t.compare( k, 2, "::" ) != 0 ) break;
				t.erase( 0, k + 2 );
			}
			const std::size_t b = t.find_first_not_of( " \t\r\n" );
			if( b == std::string::npos ) continue;
			t = t.substr( b, t.find_last_not_of( " \t\r\n" ) - b + 1 );
			if( !out.empty() && out.find( t ) != std::string::npos ) continue;
			if( !out.empty() ) out += "; ";
			out += t;
			++taken;
		}
		if( tLogCapture->mFirstReason.empty() ) tLogCapture->mFirstReason = out;
		return out;
	}

	std::string ScopedLogCapture::FirstReason() { return tLogCapture ? tLogCapture->mFirstReason : std::string(); }

	static Log*	global_log = 0;
	static std::string& GlobalLogFileName()
	{
		// Logging can be recreated by another static object's destructor.
		static auto* filename = new std::string( "RISELog.txt" );
		return *filename;
	}

	void CreateGlobalLog( )
	{
		global_log = new Log( );

		StreamPrinter*	pA = new StreamPrinter( &std::cout, true, eLog_Console, false );
		global_log->PrintNew( pA, __FILE__, __LINE__, "stdout stream printer" );
		global_log->AddPrinter( pA );

		std::ofstream*		fs = new std::ofstream( GlobalLogFileName() );
		StreamPrinter*	pB = new StreamPrinter( fs, true, true );
		global_log->PrintNew( pB, __FILE__, __LINE__, "file stream printer" );
		global_log->AddPrinter( pB );

		safe_release( pA );
		safe_release( pB );
	}

	void SetGlobalLogFileName( const char * name )
	{
		GlobalLogFileName() = name ? name : "";
	}

	ILog* GlobalLog( )
	{
		if( !global_log ) {
			CreateGlobalLog();
		}

		return global_log;
	}

	ILogPriv* GlobalLogPriv()
	{
		if( !global_log ) {
			CreateGlobalLog();
		}

		return global_log;
	}

	// Warning! once this is called, thats it... its all over, don't call this
	// unless you totally mean it!
	void GlobalLogCleanupAndShutdown()
	{
		// Can't delete the global log because of reference counting memory tracking issues
		// Turf all the printers
		if( global_log ) {
			global_log->RemoveAllPrinters();

			delete global_log->memTracker;
			global_log->memTracker = 0;

			delete global_log;
			global_log = 0;
		}
	}
}
