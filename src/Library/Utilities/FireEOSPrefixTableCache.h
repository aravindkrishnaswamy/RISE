//////////////////////////////////////////////////////////////////////
//
//  FireEOSPrefixTableCache.h - The retention policy of the process's shared
//    fire EOS prefix tables (FireProductionAdvectionMac.mm): a small,
//    thread-safe LRU bounded by entries and by bytes.  It holds no Metal
//    type, so the policy is tested without a GPU (FireSolverTest).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIREEOSPREFIXTABLECACHE_
#define FIREEOSPREFIXTABLECACHE_

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace RISE
{
	//! `Key` is everything that determines a table (compared with ==).  `Table` is
	//! a reference-counted handle: evicting an entry releases only the cache's
	//! reference, so a run already using that table keeps it until it is done.
	template<typename Key,typename Table>
	class FireEOSPrefixTableCache
	{
	public:
		FireEOSPrefixTableCache(const std::size_t maximumEntries,const std::size_t maximumBytes) :
			maximumEntries_(maximumEntries),maximumBytes_(maximumBytes),clock_(0u) {}
		FireEOSPrefixTableCache(const FireEOSPrefixTableCache&)=delete;
		FireEOSPrefixTableCache& operator=(const FireEOSPrefixTableCache&)=delete;

		//! The table of `key`: the retained one, or the one `build(Table&)` makes
		//! (under the cache's lock, so concurrent runs with one key build it once).
		//! Past either bound the least recently used tables are released, never the
		//! one just built, even when it alone exceeds the byte bound.  False, with
		//! `table` and the cache unchanged, when `build` returns false.
		template<typename Build>
		bool Acquire(const Key& key,const std::size_t bytes,Build&& build,Table& table)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			for(Entry& entry:entries_)if(entry.key==key){
				entry.lastUse=++clock_;table=entry.table;return true;}
			Table built{};
			if(!build(built))return false;
			entries_.push_back(Entry{key,built,bytes,++clock_});
			while(entries_.size()>1u&&(entries_.size()>maximumEntries_||TotalBytes()>maximumBytes_)){
				std::size_t oldest=0u;
				for(std::size_t i=1u;i+1u<entries_.size();++i)
					if(entries_[i].lastUse<entries_[oldest].lastUse)oldest=i;
				entries_.erase(entries_.begin()+static_cast<std::ptrdiff_t>(oldest));
			}
			table=built;
			return true;
		}

		//! Tables retained now, and their bytes.
		std::size_t Entries() const {std::lock_guard<std::mutex> lock(mutex_);return entries_.size();}
		std::size_t Bytes() const {std::lock_guard<std::mutex> lock(mutex_);return TotalBytes();}

	private:
		struct Entry {Key key;Table table;std::size_t bytes;std::uint64_t lastUse;};
		std::size_t TotalBytes() const
		{
			std::size_t total=0u;
			for(const Entry& entry:entries_)total+=entry.bytes;
			return total;
		}
		const std::size_t maximumEntries_,maximumBytes_;
		mutable std::mutex mutex_;
		std::vector<Entry> entries_;
		std::uint64_t clock_;
	};
}

#endif
