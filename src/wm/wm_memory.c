#define _GNU_SOURCE

#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <wlr/util/log.h>
#include "wm/wm_memory.h"

struct mapping {
    uintptr_t start, end;
    char access[5];
    char file[2];
    unsigned long modified; // kB, 0 if everything can be read again from the file
};

/* Another thread might put something else in the place of a mapping which was just read */
static bool single_threaded(){
    struct stat tasks;
    return !stat("/proc/self/task", &tasks) && tasks.st_nlink == 3;
}

static void drop(const struct mapping* mapping){
    if(mapping->start == mapping->end || *mapping->file != '/' || mapping->access[1] == 'w' || mapping->access[3] == 's' || mapping->modified) return;
    void* start = (void*)mapping->start;
    if(madvise(start, mapping->end - mapping->start, MADV_DONTNEED)) wlr_log_errno(WLR_ERROR, "Cannot drop the memory at %p", start);
}

static void drop_files(){
    FILE* smaps = fopen("/proc/self/smaps", "re");
    if(!smaps){
        wlr_log_errno(WLR_ERROR, "Cannot read the memory mappings");
        return;
    }
    struct mapping mapping = { 0 };
    char* line = NULL;
    size_t size = 0;
    while(getline(&line, &size, smaps) > 0){
        struct mapping next = { 0 };
        unsigned long amount;
        if(sscanf(line, "%lx-%lx %4s %*s %*s %*s %1s", &next.start, &next.end, next.access, next.file) >= 3){
            drop(&mapping);
            mapping = next;
        }else if(sscanf(line, "Anonymous: %lu", &amount) == 1 || sscanf(line, "Swap: %lu", &amount) == 1){
            mapping.modified += amount;
        }
    }
    drop(&mapping);
    free(line);
    fclose(smaps);
}

void wm_memory_trim(){
    malloc_trim(0);
    if(single_threaded()) drop_files();
}
