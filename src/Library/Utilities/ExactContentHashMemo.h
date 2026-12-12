#ifndef RISE_EXACT_CONTENT_HASH_MEMO_H
#define RISE_EXACT_CONTENT_HASH_MEMO_H
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace RISE { namespace FireContentHash {
struct Span { const void* data; std::size_t bytes; };
		//! M8d: the same exact memo with a few entries (least recently used replaced),
		//! for a content hash re-evaluated on several live objects in turn. Each hit
		//! compares every input byte with a retained copy, so it returns exactly the
		//! value the hash would recompute.
		template<std::size_t Capacity> class ExactContentHashMemoSet
		{
		public:
			static_assert(Capacity > 0u, "memo capacity must be positive");
			std::size_t RetainedInputBytes()
			{
				std::lock_guard<std::mutex> lock(mutex_);
				std::size_t bytes = 0;
				for (const Entry& entry : entries_)
					for (const auto& copy : entry.copies) bytes += copy.size();
				return bytes;
			}
			template<std::size_t N,typename Hash>
			std::uint64_t Evaluate(const std::array<Span,N>& spans,const Hash& hash)
			{
				std::lock_guard<std::mutex> lock(mutex_);
				++clock_;
				for(Entry& entry:entries_){
					bool hit=entry.valid&&entry.copies.size()==N;
					for(std::size_t index=0u;hit&&index<N;++index)hit=entry.copies[index].size()==spans[index].bytes&&
						(spans[index].bytes==0u||std::memcmp(entry.copies[index].data(),spans[index].data,
							spans[index].bytes)==0);
					if(hit){entry.used=clock_;return entry.value;}
				}
				Entry* victim=&entries_[0];
				for(Entry& entry:entries_)if(!entry.valid||entry.used<victim->used){victim=&entry;if(!entry.valid)break;}
				victim->valid=false;const std::uint64_t value=hash();victim->copies.resize(N);
				for(std::size_t index=0u;index<N;++index){
					const unsigned char* first=static_cast<const unsigned char*>(spans[index].data);
					if(spans[index].bytes) victim->copies[index].assign(first,first+spans[index].bytes);
					else victim->copies[index].clear();}
				victim->value=value;victim->used=clock_;victim->valid=true;return value;
			}
		private:
			struct Entry { bool valid=false;std::uint64_t value=0u,used=0u;
				std::vector<std::vector<unsigned char> > copies; };
			std::mutex mutex_;std::uint64_t clock_=0u;std::array<Entry,Capacity> entries_;
		};

// A run retains its most recent packet and radiation inputs independently.
using SourceMemo = ExactContentHashMemoSet<1u>;
} }
#endif
