#include <json.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm_ipc.h"

#include "layout.h"

#define INITIAL_SIZE 16

static struct newm_mark* find(struct newm_layout* layout, const char* name){
    void* mark = NULL;
    if(layout->marks) lh_table_lookup_ex(layout->marks, name, &mark);
    return mark;
}

struct newm_view* newm_marks_find(struct newm_layout* layout, const char* name){
    const struct newm_mark* mark = find(layout, name);
    return mark ? mark->view : NULL;
}

static void destroy(struct newm_mark* mark){
    lh_table_delete(mark->view->layout->marks, mark->name);
    wl_list_remove(&mark->link);
    free(mark);
}

void newm_marks_add(struct newm_view* view, const char* name){
    struct newm_layout* layout = view->layout;
    struct newm_mark* mark = find(layout, name);
    if(mark && mark->view == view) return;
    if(mark) newm_marks_remove(layout, name);

    if(!layout->marks) layout->marks = lh_kchar_table_new(INITIAL_SIZE, NULL);
    size_t length = strlen(name) + 1;
    mark = malloc(sizeof(struct newm_mark) + length);
    if(!layout->marks || !mark) abort();
    mark->view = view;
    memcpy(mark->name, name, length);
    wl_list_insert(view->marks.prev, &mark->link);
    if(lh_table_insert(layout->marks, mark->name, mark)) abort();
    wm_ipc_window_event(view->wm_view, "mark");
}

bool newm_marks_remove(struct newm_layout* layout, const char* name){
    struct newm_mark* mark = find(layout, name);
    if(!mark) return false;
    struct newm_view* view = mark->view;
    destroy(mark);
    wm_ipc_window_event(view->wm_view, "mark");
    return true;
}

void newm_marks_clear(struct newm_view* view){
    struct newm_mark* mark, *tmp;
    wl_list_for_each_safe(mark, tmp, &view->marks, link) destroy(mark);
}
