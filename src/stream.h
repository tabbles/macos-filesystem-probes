// One FSEvents stream and what it has delivered so far. Paths are relative to the watched folder.
#ifndef STREAM_H
#define STREAM_H
#include "probe.h"
#include <CoreServices/CoreServices.h>
#include <pthread.h>

#define DIRECTORY_LEVEL 0x80000000u                          // ours: leave out FileEvents

typedef struct { char path[512]; uint32_t flags; uint64_t id, file_id; bool live; } event;
typedef struct {
    FSEventStreamRef stream; dispatch_queue_t queue;
    pthread_mutex_t lock; pthread_cond_t wake;
    event *v; size_t n, cap, done_at;                        // done_at: events before HistoryDone
    bool history_done; double last_ms;
    char prefix[3][PATH_MAX];                               // real path, path without firmlinks, path on the device
} watcher;

watcher *watch(const char *path, bool device, uint64_t since, uint32_t extra);
void unwatch(watcher *w);
void nap(watcher *w, double ms);                             // lock held
bool await_history(watcher *w, double ms);
bool await_path(watcher *w, size_t from, const char *path, double ms);
bool settle(watcher *w, double quiet, double ms);
void await_ready(watcher *w, int top);                       // writes marker files into `top`
#endif
