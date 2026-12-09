// SPDX-License-Identifier: MIT
// Per-process problem sender for nabu's immediate, bounded RAM capture channel.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>

namespace nabuproblem {
constexpr unsigned kMaxReports=24u;
constexpr unsigned kMaxExceptions=1u;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static std::atomic<unsigned> reports{0},exceptions{0};
static unsigned event;
static uint64_t seenHashes[kMaxReports]{};
static size_t seenLengths[kMaxReports]{};
static unsigned seenCount=0;
static inline uint64_t hashText(const char *text,size_t bytes) {
    uint64_t hash=14695981039346656037ULL;
    for(size_t i=0;i<bytes;++i) {
        hash^=static_cast<unsigned char>(text[i]);
        hash*=1099511628211ULL;
    }
    return hash;
}
template<class Marker>
static void send(Marker mark,const char *text,bool exception=false) {
    if(!text||!text[0])return;
    const unsigned limit=exception?kMaxExceptions:kMaxReports;
    auto &quota=exception?exceptions:reports;
    if(quota.load(std::memory_order_relaxed)>=limit)return;
    pthread_mutex_lock(&lock);
    const unsigned used=quota.load(std::memory_order_relaxed);
    if(used>=limit){pthread_mutex_unlock(&lock);return;}
    // At most 512 chars per event, 52 per line. Deduplicate repeated non-exception
    // warnings so boot-time capability noise cannot exhaust the diagnostic budget.
    const size_t bytes=strnlen(text,512);
    if(!exception) {
        const uint64_t digest=hashText(text,bytes);
        for(unsigned i=0;i<seenCount;++i) {
            if(seenLengths[i]==bytes && seenHashes[i]==digest) {
                pthread_mutex_unlock(&lock);
                return;
            }
        }
        if(seenCount<kMaxReports) {
            seenHashes[seenCount]=digest;
            seenLengths[seenCount]=bytes;
            ++seenCount;
        }
    }
    quota.store(used+1,std::memory_order_relaxed);
    const unsigned id=++event;
    for(size_t at=0;at<bytes;at+=52) {
        char line[64];
        const unsigned count=unsigned(bytes-at>52?52:bytes-at);
        std::snprintf(line,sizeof(line),"E%u/%u %.*s",id,unsigned(at/52),int(count),text+at);
        mark(0x6d00);
        for(unsigned i=0;i<sizeof(line)-1 && line[i];++i) {
            unsigned char ch=static_cast<unsigned char>(line[i]);
            mark(0x6d00u|(ch>=32 && ch<127?ch:static_cast<unsigned char>('_')));
        }
        mark(0x6dff);
    }
    pthread_mutex_unlock(&lock);
}
}
