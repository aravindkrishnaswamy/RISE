//////////////////////////////////////////////////////////////////////
//
//  FireRunConfigEnvironment.h - a fire run configuration from the
//  process environment, for tools and tests only
//
//  The fire library never reads the process environment for its run
//  settings (src/Library/Utilities/FireRunConfig.h; AbiAndCodeInvariantsTest
//  bans it under src/Library).  A tool or test that keeps the historical
//  command-line behaviour -- RISE_FIRE_* variables steering a capstone or a
//  diagnostic run -- builds the run's configuration here, at its own
//  boundary, and passes it down explicitly.  Each setting takes the exact
//  text of the variable of the same name; an unset variable leaves the
//  setting unset.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_TOOLS_FIRE_RUN_CONFIG_ENVIRONMENT_H
#define RISE_TOOLS_FIRE_RUN_CONFIG_ENVIRONMENT_H

#include "../src/Library/Utilities/FireRunConfig.h"

#include <cstddef>
#include <cstdlib>

namespace RISE
{
	//! Every FireRunSetting whose documented variable is set in this process's
	//! environment, with that variable's text.
	inline FireRunConfig FireRunConfigFromEnvironment()
	{
		FireRunConfig config;
		for(std::size_t index=0u;index<FireRunConfig::SettingCount;++index){
			const FireRunSetting setting=static_cast<FireRunSetting>(index);
			if(const char* text=std::getenv(FireRunConfig::Name(setting)))config.Set(setting,text);
		}
		return config;
	}
}

#endif
