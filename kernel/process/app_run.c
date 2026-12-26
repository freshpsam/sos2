#include "thread.h"
#include "desktop/apps.h"
#include "desktop/page_host.h"

/* Shell's test runs (SYS_APP_RUN): a program from memory in a process of its
 * own, whose output, last frame and end its Shell collects. */

void release_run(struct app_run *run) {
    page_host_preview_close(run->preview);
    vm_cpu_free(run, PAGES(sizeof(*run)));
}

/* Never block a child on a full capture buffer. The byte count is explicit:
 * output can contain NULs and need not be text. */
int32_t capture(struct process *p, user_ptr address, user_reg size) {
    struct app_run *run = p->test;
    struct user_run_result *out = &run->result;
    if (size > INT32_MAX) return USER_EINVAL;
    if (size && size - 1 > (user_ptr)-1 - address) return USER_EFAULT;
    unsigned room = sizeof(out->output) - out->size;
    unsigned n = size > room ? room : (unsigned)size;
    if (n && !vm_copy_from_user(&p->space, out->output + out->size, address, n))
        return USER_EFAULT;
    out->size += n;
    if (n < size) {
        /* Keep the beginning and a rolling tail so a final diagnostic or
         * stack trace survives verbose output. Drop the middle in O(1). */
        char *tail = out->output + sizeof(out->output) - USER_RUN_TAIL;
        unsigned bytes = (unsigned)size - n;
        if (bytes > USER_RUN_TAIL) bytes = USER_RUN_TAIL;
        address += size - bytes;
        unsigned first = USER_RUN_TAIL - run->tail;
        if (first > bytes) first = bytes;
        if (!vm_copy_from_user(&p->space, tail + run->tail, address, first) ||
            !vm_copy_from_user(&p->space, tail, address + first, bytes - first))
            return USER_EFAULT;
        run->tail = (run->tail + bytes) % USER_RUN_TAIL;
        out->truncated = 1;
    }
    return (int32_t)size;
}

/* Unlike a desktop close, cancellation can also catch a queued launch or a
 * partially loaded image. The normal service worker still owns teardown. */
void end_run(struct app_run *run, unsigned reason) {
    struct process *p = run->child;
    if (!p || (!p->restart && p->ended)) return;
    run->result.reason = reason;
    p->restart = false;
    set_ended(p);
    p->reap_pending = true;
}

static int32_t start_run(struct process *p, struct app_run *run, user_ptr address) {
    struct user_run_request *req = &run->request;
    if (!vm_copy_from_user(&p->space, req, address, sizeof(*req))) return USER_EFAULT;
    if (req->size > sizeof(req->input) || !app_id_valid(req->id) ||
        req->file[0] != '.' || req->file[7]) return USER_EINVAL;
    for (unsigned i = 1; i < 7; ++i) {
        char c = req->file[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z'))
            return USER_EINVAL;
    }
    const struct app *app = apps_find(req->id);
    if (!app || app->system) return USER_ENOENT;
    return open_slot(app, false, run);
}

int32_t run_call(struct process *p, user_reg op, user_ptr address, user_ptr screen,
                 user_reg screen_size) {
    struct app_run *run = p->owned;
    if (op == USER_RUN_START) {
        if (screen || screen_size) return USER_EINVAL;
        if (run) return USER_EBUSY;
        run = vm_cpu_alloc(PAGES(sizeof(*run)));
        if (!run) return USER_ENOMEM;
        memset(run, 0, sizeof(*run));
        int32_t slot = start_run(p, run, address);
        if (slot < 0) {
            vm_cpu_free(run, PAGES(sizeof(*run)));
            return slot;
        }
        p->owned = run;
        return 0;
    }
    if (!run) return USER_ESRCH;
    if (op == USER_RUN_CANCEL) {
        if (address || screen || screen_size) return USER_EINVAL;
        end_run(run, USER_RUN_CANCELLED);
        return 0;
    }
    if (op != USER_RUN_POLL) return USER_EINVAL;
    if (screen || screen_size) {
        uint32_t expected = page_host_surface_width() * USER_SURFACE_HEIGHT * 3u;
        if (!screen || screen_size != expected) return USER_EINVAL;
    }
    if (run->child) return 0;
    if (screen && run->result.frames) {
        int32_t rc = page_host_preview_copy(run->preview, &p->space, screen);
        if (rc < 0) return rc;
    }
    /* Copy the tail in chronological order. A bad destination leaves the
     * result intact for another POLL. */
    size_t prefix = sizeof(run->result) - USER_RUN_TAIL;
    const char *tail = run->result.output + USER_RUN_OUTPUT_MAX - USER_RUN_TAIL;
    unsigned first = USER_RUN_TAIL - run->tail;
    if (address > (user_ptr)-1 - (sizeof(run->result) - 1) ||
        !vm_copy_to_user(&p->space, address, &run->result, prefix) ||
        !vm_copy_to_user(&p->space, address + prefix, tail + run->tail, first) ||
        !vm_copy_to_user(&p->space, address + prefix + first, tail, run->tail)) return USER_EFAULT;
    p->owned = 0;
    release_run(run);
    return 1;
}
