#include <malloc.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <wlr/util/log.h>

#include "wm/wm_memory.h"

#define LARGE (128 * 1024)

static bool refuses_huge_pages = false;

void wm_memory_allow_huge_pages(bool allowed){
    if(refuses_huge_pages) prctl(PR_SET_THP_DISABLE, !allowed, 0, 0, 0);
}

static void handle_fork(void){
    wm_memory_allow_huge_pages(true);
}

/* By default the first large buffer to be freed moves all of the following ones to the heap, which keeps them */
void wm_memory_init(){
    mallopt(M_MMAP_THRESHOLD, LARGE);
    mallopt(M_TRIM_THRESHOLD, LARGE);

    /* 2 MB at once, most of which stays unused. Nothing to do if it is inherited, then it is meant for the programs as well */
    if(prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0)) return;
    refuses_huge_pages = !pthread_atfork(NULL, NULL, handle_fork) && !prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
    if(!refuses_huge_pages) wlr_log_errno(WLR_INFO, "Huge pages stay enabled");
}

void wm_memory_trim(){
    malloc_trim(0);
}
