//////////////////////////////////////////////////////////////////////
//
//  TestChildProcess.h - Spawn this test binary as a child with a
//    controlled environment and its output in a log file, on POSIX
//    (fork/execve) and Windows (CreateProcessW).
//
//    The child gets the parent's environment without any variable whose
//    name starts with one of `dropPrefixes`, plus `extra` ("NAME=value").
//    Interrupt asks a rise-sim worker child to stop at a safe point:
//    SIGINT on POSIX, the worker's stop file on Windows (rise-sim honours
//    both; Windows has no signal to send).
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_TESTS_TEST_CHILD_PROCESS_H
#define RISE_TESTS_TEST_CHILD_PROCESS_H

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#if defined(_WIN32)
	#ifndef NOMINMAX
		#define NOMINMAX
	#endif
	#ifndef WIN32_LEAN_AND_MEAN
		#define WIN32_LEAN_AND_MEAN
	#endif
	#include <windows.h>
	#include <cwchar>
#else
	#include <csignal>
	#include <fcntl.h>
	#include <sys/wait.h>
	#include <unistd.h>
	extern char** environ;
#endif

namespace RISE
{
namespace TestSupport
{
#if defined(_WIN32)
	using ChildProcess = HANDLE;
	inline ChildProcess NoChildProcess() { return nullptr; }
#else
	using ChildProcess = pid_t;
	inline ChildProcess NoChildProcess() { return -1; }
#endif

	inline bool HasAnyPrefix( const std::string& entry, const std::vector<std::string>& prefixes )
	{
		for( const auto& prefix : prefixes )
			if( entry.rfind(prefix,0) == 0 ) return true;
		return false;
	}

#if defined(_WIN32)
	inline std::wstring WidenForChild( const std::string& text )
	{
		if( text.empty() ) return std::wstring();
		const int length = MultiByteToWideChar(CP_ACP,0,text.data(),static_cast<int>(text.size()),nullptr,0);
		std::wstring wide(static_cast<std::size_t>(length),L'\0');
		MultiByteToWideChar(CP_ACP,0,text.data(),static_cast<int>(text.size()),&wide[0],length);
		return wide;
	}

	// One argument quoted so CommandLineToArgvW (and the CRT) give it back unchanged.
	inline void AppendQuotedArgument( std::wstring& line, const std::wstring& argument )
	{
		if( !line.empty() ) line.push_back(L' ');
		if( !argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos ) {
			line += argument;
			return;
		}
		line.push_back(L'"');
		for( std::size_t i=0; ; ++i ) {
			std::size_t backslashes = 0;
			while( i < argument.size() && argument[i] == L'\\' ) { ++i; ++backslashes; }
			if( i == argument.size() ) { line.append(backslashes*2,L'\\'); break; }
			if( argument[i] == L'"' ) { line.append(backslashes*2+1,L'\\'); line.push_back(L'"'); }
			else { line.append(backslashes,L'\\'); line.push_back(argument[i]); }
		}
		line.push_back(L'"');
	}
#endif

	//! Starts `self` with `arguments`; stdout and stderr go to `log` (truncated).
	inline ChildProcess SpawnChild( const std::filesystem::path& self, const std::vector<std::string>& arguments,
		const std::vector<std::string>& dropPrefixes, const std::vector<std::string>& extra,
		const std::filesystem::path& log )
	{
		std::cout.flush(); std::cerr.flush();
#if defined(_WIN32)
		// Environment block: sorted (case-insensitively, as Windows keeps it), drive
		// entries ("=C:=...") first, double-NUL terminated.
		std::vector<std::wstring> environment;
		if( wchar_t* block = GetEnvironmentStringsW() ) {
			for( const wchar_t* entry = block; *entry; entry += wcslen(entry)+1 ) {
				const std::wstring wide(entry);
				std::string narrow;
				for( wchar_t c : wide ) narrow.push_back(c < 128 ? static_cast<char>(c) : '?');
				if( !HasAnyPrefix(narrow,dropPrefixes) ) environment.push_back(wide);
			}
			FreeEnvironmentStringsW(block);
		}
		for( const auto& e : extra ) {
			const std::wstring wide = WidenForChild(e);
			const std::wstring name = wide.substr(0,wide.find(L'=')+1);
			environment.erase(std::remove_if(environment.begin(),environment.end(),[&](const std::wstring& existing) {
				return _wcsnicmp(existing.c_str(),name.c_str(),name.size()) == 0; }),environment.end());
			environment.push_back(wide);
		}
		std::sort(environment.begin(),environment.end(),[](const std::wstring& a,const std::wstring& b) {
			return _wcsicmp(a.c_str(),b.c_str()) < 0; });
		std::wstring block;
		for( const auto& e : environment ) { block += e; block.push_back(L'\0'); }
		block.push_back(L'\0');

		std::wstring commandLine;
		AppendQuotedArgument(commandLine,self.wstring());
		for( const auto& a : arguments ) AppendQuotedArgument(commandLine,WidenForChild(a));

		SECURITY_ATTRIBUTES inherit{};
		inherit.nLength = sizeof(inherit);
		inherit.bInheritHandle = TRUE;
		HANDLE output = CreateFileW(log.wstring().c_str(),GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
			&inherit,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
		HANDLE input = CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,nullptr);
		if( output == INVALID_HANDLE_VALUE || input == INVALID_HANDLE_VALUE ) {
			if( output != INVALID_HANDLE_VALUE ) CloseHandle(output);
			if( input != INVALID_HANDLE_VALUE ) CloseHandle(input);
			return NoChildProcess();
		}
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		startup.dwFlags = STARTF_USESTDHANDLES;
		startup.hStdInput = input;
		startup.hStdOutput = output;
		startup.hStdError = output;
		PROCESS_INFORMATION process{};
		const BOOL started = CreateProcessW(self.wstring().c_str(),&commandLine[0],nullptr,nullptr,TRUE,
			CREATE_UNICODE_ENVIRONMENT|CREATE_NO_WINDOW,&block[0],nullptr,&startup,&process);
		CloseHandle(output);
		CloseHandle(input);
		if( !started ) return NoChildProcess();
		CloseHandle(process.hThread);
		return process.hProcess;
#else
		std::vector<std::string> env;
		for( char** e = environ; *e; ++e ) {
			const std::string s = *e;
			if( !HasAnyPrefix(s,dropPrefixes) ) env.push_back(s);
		}
		for( const auto& e : extra ) env.push_back(e);
		std::vector<std::string> argv{self.string()};
		argv.insert(argv.end(),arguments.begin(),arguments.end());
		std::vector<char*> a, p;
		for( auto& s : argv ) a.push_back(&s[0]);
		a.push_back(nullptr);
		for( auto& s : env ) p.push_back(&s[0]);
		p.push_back(nullptr);
		const pid_t child = ::fork();
		if( child == 0 ) {
			const int fd = ::open(log.c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600);
			if( fd >= 0 ) { ::dup2(fd,1); ::dup2(fd,2); }
			::execve(a[0],a.data(),p.data());
			::_exit(127);
		}
		return child;
#endif
	}

	//! Blocks until the child exits: its exit code, 128 + signal, or -1.
	inline int WaitChild( ChildProcess child )
	{
#if defined(_WIN32)
		if( !child ) return -1;
		WaitForSingleObject(child,INFINITE);
		DWORD code = 0;
		const BOOL ok = GetExitCodeProcess(child,&code);
		CloseHandle(child);
		return ok ? static_cast<int>(code) : -1;
#else
		if( child <= 0 ) return -1;
		int status = 0;
		while( ::waitpid(child,&status,0) < 0 ) if( errno != EINTR ) return -1;
		if( WIFEXITED(status) ) return WEXITSTATUS(status);
		if( WIFSIGNALED(status) ) return 128 + WTERMSIG(status);
		return -1;
#endif
	}

	//! True once the child has exited (and is reaped), with `code` as WaitChild.
	inline bool PollChild( ChildProcess child, int& code )
	{
#if defined(_WIN32)
		if( WaitForSingleObject(child,0) != WAIT_OBJECT_0 ) return false;
		DWORD exitCode = 0;
		code = GetExitCodeProcess(child,&exitCode) ? static_cast<int>(exitCode) : -1;
		CloseHandle(child);
		return true;
#else
		int status = 0;
		if( ::waitpid(child,&status,WNOHANG) != child ) return false;
		code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
		return true;
#endif
	}

	//! Asks a rise-sim worker child to stop at its next safe point.
	inline void InterruptWorkerChild( ChildProcess child, const std::filesystem::path& cacheDirectory,
		const char* stopFileName )
	{
#if defined(_WIN32)
		(void)child;
		std::ofstream(cacheDirectory/stopFileName,std::ios::trunc).close();
#else
		(void)cacheDirectory; (void)stopFileName;
		::kill(child,SIGINT);
#endif
	}
}
}

#endif
