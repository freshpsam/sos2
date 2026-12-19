/* The temporary volume's file system (include/ramfs.h). The region's first
 * pages hold the nodes; the rest are 4 KiB pages for files' data and their
 * indexes, the free ones in a list threaded through their first two bytes.
 * A file's index pages each name 2048 data pages, 0 for a hole, so a file
 * reaches 32 MiB with four of them. Bytes past a file's end are always zero,
 * so growing it exposes nothing old. Directories list their children, the
 * newest first. */
#include "ramfs.h"
#ifdef SOS2_RAMFS_HOST
#include <string.h>
#else
#include "platform.h"
#endif
#include "user_abi.h"

enum {
    PAGE = 4096,
    SLOTS = PAGE / 2,
    INDEXES = 4,
    NODES = 512,
    /* Keep enough nodes free for new process /tmp roots and /session, and cap
     * each private /tmp tree so one process cannot starve launches or /session. */
    ROOT_RESERVE = 64,
    PRIVATE_NODES_MAX = 128,
    NONE = 0xffff,
};

_Static_assert(INDEXES * SLOTS * (uint64_t)PAGE == RAMFS_FILE_MAX, "four index pages");

struct node {
    uint16_t parent, child, sibling, root;
    uint16_t tree_nodes;
    uint8_t type, linked;
    uint32_t refs, size, tree_pages;
    /* Above every sibling linked before it, so a directory's children (the
     * newest first) fall in serial: a listing goes on below the last one it
     * gave, whatever was linked or unlinked since. */
    uint64_t serial;
    uint16_t index[INDEXES];
    char name[RAMFS_NAME_MAX + 1];
};

static unsigned char *base;
static struct node *nodes;
static uint32_t page_count, node_pages, free_count;
static uint16_t free_head, used_nodes;
static uint64_t serials;

static void *page_at(uint16_t page) { return base + (size_t)page * PAGE; }

static uint16_t page_take(uint16_t owner) {
    uint16_t page = free_head;
    if (!page) return 0;
    memcpy(&free_head, page_at(page), sizeof(free_head));
    --free_count;
    if (nodes[owner].type) ++nodes[owner].tree_pages;
    memset(page_at(page), 0, PAGE);
    return page;
}

static void page_give(uint16_t page, uint16_t owner) {
    memcpy(page_at(page), &free_head, sizeof(free_head));
    free_head = page;
    ++free_count;
    if (nodes[owner].type && nodes[owner].tree_pages) --nodes[owner].tree_pages;
}

bool ramfs_init(void *memory, size_t bytes) {
    node_pages = (NODES * sizeof(struct node) + PAGE - 1) / PAGE;
    if (!memory || (uintptr_t)memory % PAGE || bytes % PAGE || bytes / PAGE <= node_pages ||
        bytes / PAGE > NONE)
        return false;
    base = memory;
    nodes = memory;
    page_count = (uint32_t)(bytes / PAGE);
    memset(memory, 0, (size_t)node_pages * PAGE);
    free_head = 0;
    free_count = 0;
    used_nodes = 1;
    serials = 0;
    /* Pages go out in ascending order. */
    for (uint32_t page = page_count; page-- > node_pages;) {
        memcpy(page_at((uint16_t)page), &free_head, sizeof(free_head));
        free_head = (uint16_t)page;
        ++free_count;
    }
    nodes[0] = (struct node){.child = NONE, .sibling = NONE, .type = RAMFS_DIR, .linked = 1};
    return true;
}

uint32_t ramfs_pages(void) { return page_count - node_pages; }

uint32_t ramfs_free_pages(void) { return free_count; }

/* The slot naming a file's data page, its index page made when asked. */
static uint16_t *slot(struct node *n, uint32_t page, bool make) {
    unsigned k = page / SLOTS;
    if (k >= INDEXES) return 0;
    if (!n->index[k] && (!make || !(n->index[k] = page_take(n->root)))) return 0;
    return (uint16_t *)page_at(n->index[k]) + page % SLOTS;
}

/* Pages past size given back, and the last kept page zeroed past size. */
static void cut(struct node *n, uint32_t size) {
    uint32_t keep = (uint32_t)(((uint64_t)size + PAGE - 1) / PAGE);
    for (unsigned k = 0; k < INDEXES; ++k) {
        if (!n->index[k]) continue;
        uint16_t *slots = page_at(n->index[k]);
        bool used = false;
        for (unsigned s = 0; s < SLOTS; ++s) {
            if (!slots[s]) continue;
            if (k * SLOTS + s >= keep) {
                page_give(slots[s], n->root);
                slots[s] = 0;
            } else used = true;
        }
        if (!used) {
            page_give(n->index[k], n->root);
            n->index[k] = 0;
        }
    }
    uint16_t *last = size % PAGE ? slot(n, size / PAGE, false) : 0;
    if (last && *last) memset((unsigned char *)page_at(*last) + size % PAGE, 0, PAGE - size % PAGE);
}

static void node_free(unsigned id) {
    uint16_t owner = nodes[id].root;
    cut(&nodes[id], 0);
    if (id != owner && nodes[owner].type && nodes[owner].tree_nodes) --nodes[owner].tree_nodes;
    if (used_nodes) --used_nodes;
    nodes[id] = (struct node){0};
}

static unsigned node_take(unsigned root, unsigned type, const char *name, size_t length) {
    if (root && root != NONE &&
        (nodes[root].tree_nodes >= PRIVATE_NODES_MAX || used_nodes + ROOT_RESERVE >= NODES))
        return NONE;
    for (unsigned id = 1; id < NODES; ++id) {
        if (nodes[id].type) continue;
        uint16_t owner = root == NONE ? (uint16_t)id : (uint16_t)root;
        nodes[id] =
            (struct node){.child = NONE, .sibling = NONE, .root = owner, .type = (uint8_t)type};
        memcpy(nodes[id].name, name, length);
        nodes[id].name[length] = 0;
        ++used_nodes;
        if (root != NONE) ++nodes[owner].tree_nodes;
        return id;
    }
    return NONE;
}

static void link_node(unsigned dir, unsigned id) {
    nodes[id].serial = ++serials;
    nodes[id].parent = (uint16_t)dir;
    nodes[id].sibling = nodes[dir].child;
    nodes[dir].child = (uint16_t)id;
    nodes[id].linked = 1;
}

static void unlink_node(unsigned id) {
    uint16_t *at = &nodes[nodes[id].parent].child;
    while (*at != id) at = &nodes[*at].sibling;
    *at = nodes[id].sibling;
    nodes[id].sibling = NONE;
    nodes[id].linked = 0;
}

/* Out of the tree: gone now unless it is open. */
static void drop(unsigned id) {
    unlink_node(id);
    if (!nodes[id].refs) node_free(id);
}

unsigned ramfs_private_root(void) {
    unsigned root = node_take(NONE, RAMFS_DIR, "", 0);
    if (root == NONE) return 0;
    nodes[root].linked = 1; /* retain the root between opens */
    return root;
}

/* Walk down the first child and back by parent. This handles arbitrary
 * nesting without using kernel stack space proportional to path depth. */
void ramfs_destroy_root(unsigned root) {
    if (!root) return;
    unsigned id = root;
    for (;;) {
        if (nodes[id].child != NONE) {
            id = nodes[id].child;
            continue;
        }
        if (id == root) break;
        unsigned parent = nodes[id].parent;
        drop(id);
        id = parent;
    }
    node_free(root);
}

/* Where a path leads: its node (NONE when only its last name is missing),
 * and that name in its parent directory (NONE for the root). */
struct place {
    unsigned parent, node;
    const char *name;
    size_t length;
};

static int locate(unsigned root, const char *path, struct place *p) {
    if (path[0] != '/') return USER_EINVAL;
    *p = (struct place){.parent = NONE, .node = root, .name = path, .length = 0};
    for (const char *at = path + 1; *at;) {
        const char *end = at;
        while (*end && *end != '/') ++end;
        size_t length = (size_t)(end - at);
        if (!length) return USER_EINVAL;
        if (length > RAMFS_NAME_MAX) return USER_ENAMETOOLONG;
        if (p->node == NONE) return USER_ENOENT;
        if (nodes[p->node].type != RAMFS_DIR) return USER_ENOTDIR;
        p->parent = p->node;
        p->name = at;
        p->length = length;
        p->node = NONE;
        for (unsigned id = nodes[p->parent].child; id != NONE; id = nodes[id].sibling)
            if (!memcmp(nodes[id].name, at, length) && !nodes[id].name[length]) {
                p->node = id;
                break;
            }
        at = *end ? end + 1 : end;
    }
    return 0;
}

int ramfs_open(unsigned root, const char *path, unsigned flags, unsigned *node) {
    struct place p;
    int err = locate(root, path, &p);
    if (err) return err;
    if (p.node == NONE) {
        if (!(flags & RAMFS_CREATE)) return USER_ENOENT;
        p.node = node_take(root, RAMFS_FILE, p.name, p.length);
        if (p.node == NONE) return USER_ENOSPC;
        link_node(p.parent, p.node);
    } else {
        if ((flags & (RAMFS_CREATE | RAMFS_EXCLUSIVE)) == (RAMFS_CREATE | RAMFS_EXCLUSIVE))
            return USER_EEXIST;
        if (nodes[p.node].type != RAMFS_FILE) return USER_EISDIR;
        if (flags & RAMFS_TRUNCATE) {
            cut(&nodes[p.node], 0);
            nodes[p.node].size = 0;
        }
    }
    ++nodes[p.node].refs;
    *node = p.node;
    return 0;
}

int ramfs_open_dir(unsigned root, const char *path, unsigned *node) {
    struct place p;
    int err = locate(root, path, &p);
    if (err) return err;
    if (p.node == NONE) return USER_ENOENT;
    if (nodes[p.node].type != RAMFS_DIR) return USER_ENOTDIR;
    ++nodes[p.node].refs;
    *node = p.node;
    return 0;
}

void ramfs_release(unsigned node) {
    struct node *n = &nodes[node];
    if (n->refs) --n->refs;
    if (!n->refs && !n->linked && node) node_free(node);
}

uint32_t ramfs_size(unsigned node) { return nodes[node].size; }

int ramfs_read(unsigned node, uint32_t offset, void *out, uint32_t size) {
    struct node *n = &nodes[node];
    if (n->type != RAMFS_FILE) return USER_EISDIR;
    if (offset >= n->size) return 0;
    if (size > n->size - offset) size = n->size - offset;
    unsigned char *to = out;
    for (uint32_t done = 0; done < size;) {
        uint32_t at = offset + done, within = at % PAGE;
        uint32_t step = PAGE - within < size - done ? PAGE - within : size - done;
        uint16_t *s = slot(n, at / PAGE, false);
        if (s && *s) memcpy(to + done, (unsigned char *)page_at(*s) + within, step);
        else memset(to + done, 0, step);
        done += step;
    }
    return (int)size;
}

int ramfs_write(unsigned node, uint32_t offset, const void *data, uint32_t size) {
    struct node *n = &nodes[node];
    if (n->type != RAMFS_FILE) return USER_EISDIR;
    if (!size) return 0;
    if (offset > RAMFS_FILE_MAX || size > RAMFS_FILE_MAX - offset) return USER_EFBIG;
    uint32_t first = offset / PAGE, last = (offset + size - 1) / PAGE, needed = 0;
    for (unsigned k = first / SLOTS; k <= last / SLOTS; ++k) needed += !n->index[k];
    for (uint32_t page = first; page <= last; ++page) {
        uint16_t *s = slot(n, page, false);
        needed += !s || !*s;
    }
    if (needed > free_count) return USER_ENOSPC;
    if (n->root) {
        uint32_t total = ramfs_pages();
        uint32_t reserve = total / 4, limit = total / 2;
        if (free_count - needed < reserve || nodes[n->root].tree_pages + needed > limit)
            return USER_ENOSPC;
    }
    const unsigned char *from = data;
    for (uint32_t done = 0; done < size;) {
        uint32_t at = offset + done, within = at % PAGE;
        uint32_t step = PAGE - within < size - done ? PAGE - within : size - done;
        uint16_t *s = slot(n, at / PAGE, true);
        if (!*s) *s = page_take(n->root);
        memcpy((unsigned char *)page_at(*s) + within, from + done, step);
        done += step;
    }
    if (offset + size > n->size) n->size = offset + size;
    return (int)size;
}

int ramfs_truncate(unsigned node, uint32_t size) {
    struct node *n = &nodes[node];
    if (n->type != RAMFS_FILE) return USER_EISDIR;
    if (size > RAMFS_FILE_MAX) return USER_EFBIG;
    if (size < n->size) cut(n, size);
    n->size = size;
    return 0;
}

static void describe(unsigned id, const char *name, struct ramfs_entry *e) {
    e->type = nodes[id].type;
    e->size = nodes[id].type == RAMFS_FILE ? nodes[id].size : 0;
    size_t length = strlen(name);
    memcpy(e->name, name, length + 1);
}

int ramfs_read_dir(unsigned node, uint64_t *position, struct ramfs_entry *e) {
    if (nodes[node].type != RAMFS_DIR) return USER_ENOTDIR;
    /* The position is 0 at the start, then 1 plus the serial of the child
     * given last: the next is the first older one. */
    unsigned id = nodes[node].child;
    if (*position)
        while (id != NONE && nodes[id].serial >= *position - 1) id = nodes[id].sibling;
    if (id == NONE) return 0;
    describe(id, nodes[id].name, e);
    *position = nodes[id].serial + 1;
    return 1;
}

int ramfs_stat(unsigned root, const char *path, struct ramfs_entry *e) {
    struct place p;
    int err = locate(root, path, &p);
    if (err) return err;
    if (p.node == NONE) return USER_ENOENT;
    describe(p.node, p.node != root ? nodes[p.node].name : "/", e);
    return 0;
}

int ramfs_mkdir(unsigned root, const char *path) {
    struct place p;
    int err = locate(root, path, &p);
    if (err) return err;
    if (p.node != NONE) return USER_EEXIST;
    unsigned id = node_take(root, RAMFS_DIR, p.name, p.length);
    if (id == NONE) return USER_ENOSPC;
    link_node(p.parent, id);
    return 0;
}

int ramfs_remove(unsigned root, const char *path) {
    struct place p;
    int err = locate(root, path, &p);
    if (err) return err;
    if (p.node == NONE) return USER_ENOENT;
    if (p.node == root) return USER_EINVAL;
    if (nodes[p.node].type == RAMFS_DIR && nodes[p.node].child != NONE) return USER_ENOTEMPTY;
    drop(p.node);
    return 0;
}

int ramfs_rename(unsigned root, const char *from, const char *to) {
    struct place a, b;
    int err = locate(root, from, &a);
    if (err) return err;
    if (a.node == NONE) return USER_ENOENT;
    if (a.node == root) return USER_EINVAL;
    err = locate(root, to, &b);
    if (err) return err;
    if (b.parent == NONE) return USER_EINVAL;
    /* Never below itself. */
    for (unsigned dir = b.parent;; dir = nodes[dir].parent) {
        if (dir == a.node) return USER_EINVAL;
        if (dir == root) break;
    }
    if (b.node == a.node) return 0;
    if (b.node != NONE) {
        if (nodes[b.node].type == RAMFS_DIR) {
            if (nodes[a.node].type != RAMFS_DIR) return USER_EISDIR;
            if (nodes[b.node].child != NONE) return USER_ENOTEMPTY;
        } else if (nodes[a.node].type == RAMFS_DIR) return USER_ENOTDIR;
        drop(b.node);
    }
    unlink_node(a.node);
    memcpy(nodes[a.node].name, b.name, b.length);
    nodes[a.node].name[b.length] = 0;
    link_node(b.parent, a.node);
    return 0;
}
