/* SPDX-License-Identifier: GPL-3.0-only */
#include "game.h"

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/user.h>

typedef struct
{
    uint32_t app_id;
    uint64_t unknown1;
    char title_id[10];
    uint32_t apptype;
    char unknown2[0x36];
} AppInfo;
extern int sceKernelGetAppInfo(pid_t, AppInfo *);
extern int sceShellCoreUtilGetAppLaunchedParamString(uint32_t, const char *, char *, size_t);

/* SDK-private dynlib module record (same layout as ps-patch-system's dynlib.h). */
typedef struct
{
    uintptr_t next, path, unknown0[2];
    unsigned refcount;
    uintptr_t handle;
    uintptr_t mapbase, mapsize, textsize, database, datasize, unknown1, unknown1size;
    uintptr_t entry, unknown2, vaddrbase;
} Module;

static void *sysctl_alloc(int *mib, unsigned miblen, size_t *size)
{
    size_t n = 0;
    if (sysctl(mib, miblen, NULL, &n, NULL, 0) || !n)
        return NULL;
    n += n / 4;
    void *data = malloc(n);
    if (data && sysctl(mib, miblen, data, &n, NULL, 0))
    {
        free(data);
        return NULL;
    }
    *size = n;
    return data;
}

/* The first module in the process's dynlib list without a handle is the eboot. */
static int main_module(pid_t pid, Module *out)
{
    uintptr_t proc = kernel_get_proc(pid), node = 0;
    if (!proc || kernel_copyout(proc + 0x3e8, &node, sizeof(node)))
        return -1;
    for (unsigned i = 0; i < 512 && node; i++)
    {
        if (kernel_copyout(node, &node, sizeof(node)) || !node || kernel_copyout(node, out, sizeof(*out)))
            return -1;
        if (!out->handle)
            return 0;
    }
    return -1;
}

static int known_title(const char *id)
{
    static const char *const titles[] = {"PPSA38500", "PPSA01547", "PPSA29660"};
    for (size_t i = 0; i < sizeof(titles) / sizeof(titles[0]); i++)
        if (!strncmp(id, titles[i], 9))
            return 1;
    return 0;
}

int game_find(Game *g)
{
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t n = 0;
    unsigned char *data = sysctl_alloc(mib, 4, &n);
    if (!data)
        return -1;
    int r = -1;
    for (size_t at = 0; at + sizeof(struct kinfo_proc) <= n;)
    {
        struct kinfo_proc *k = (void *)(data + at);
        if (k->ki_structsize < (int)sizeof(*k) || at + (size_t)k->ki_structsize > n)
            break;
        AppInfo app = {0};
        Module m;
        if (!strcmp(k->ki_comm, "eboot.bin") && !sceKernelGetAppInfo(k->ki_pid, &app) && known_title(app.title_id) &&
            !main_module(k->ki_pid, &m) && m.mapbase)
        {
            memset(g, 0, sizeof(*g));
            g->pid = k->ki_pid;
            g->base = m.mapbase;
            g->size = m.mapsize;
            memcpy(g->title, app.title_id, 9);
            if (sceShellCoreUtilGetAppLaunchedParamString(app.app_id, "CONTENT_VERSION", g->version, sizeof(g->version)))
                strcpy(g->version, "?");
            r = 0;
            break;
        }
        at += (size_t)k->ki_structsize;
    }
    free(data);
    return r;
}

static void *vmmap(const Game *g, size_t *n)
{
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)g->pid};
    return sysctl_alloc(mib, 4, n);
}

#define EACH_VMENTRY(data, n, v)                                                                          \
    for (size_t at_ = 0, rec_ = 0; at_ + offsetof(struct kinfo_vmentry, kve_path) <= (n) &&                 \
                                   (v = (void *)((data) + at_), rec_ = (size_t)v->kve_structsize,          \
                                   rec_ >= offsetof(struct kinfo_vmentry, kve_path) && at_ + rec_ <= (n)); \
         at_ += rec_)

int game_readable(const Game *g, uint64_t addr, uint64_t len)
{
    size_t n = 0;
    unsigned char *data = vmmap(g, &n);
    struct kinfo_vmentry *v;
    int ok = 0;
    if (!data || addr + len < addr)
        return 0;
    EACH_VMENTRY(data, n, v)
    if ((v->kve_protection & 1) && addr >= v->kve_start && addr + len <= v->kve_end)
    {
        ok = 1;
        break;
    }
    free(data);
    return ok;
}

size_t game_maps(const Game *g, char *out, size_t size)
{
    size_t n = 0, used = 0;
    unsigned char *data = vmmap(g, &n);
    struct kinfo_vmentry *v;
    if (!data)
        return 0;
    EACH_VMENTRY(data, n, v)
    {
        int w = snprintf(out + used, size - used, "%llx-%llx %c%c%c %s\n", (unsigned long long)v->kve_start,
                         (unsigned long long)v->kve_end, (v->kve_protection & 1) ? 'r' : '-',
                         (v->kve_protection & 2) ? 'w' : '-', (v->kve_protection & 4) ? 'x' : '-', v->kve_path);
        if (w < 0 || (size_t)w >= size - used)
            break;
        used += (size_t)w;
    }
    free(data);
    return used;
}

int game_read(const Game *g, uint64_t addr, void *out, size_t len)
{
    for (size_t done = 0; done < len;)
    {
        size_t n = len - done > 0x4000 ? 0x4000 : len - done;
        if (mdbg_copyout(g->pid, (intptr_t)(addr + done), (char *)out + done, n))
            return -1;
        done += n;
    }
    return 0;
}

/* Walk the game's page tables to the physical page and copy through the kernel's
 * direct map. Adapted from gt7patcher's write_mem (jimnastic89/gt7patcher, GPL-3.0),
 * itself adapted from ps-patch-system's proc_rw.c (Apache-2.0, illusionyy and contributors). */
int game_write(const Game *g, uint64_t address, const void *data, size_t size)
{
    unsigned char probe[64];
    if (size > sizeof(probe) || game_read(g, address, probe, size))
        return -1; /* also faults the page in */
    uintptr_t proc = kernel_get_proc(g->pid);
    uintptr_t vm = proc ? kernel_getlong(proc + KERNEL_OFFSET_PROC_P_VMSPACE) : 0;
    /* The pmap member of vmspace moved between kernels (gt7patcher's table). */
    unsigned fw = kernel_get_fw_version() >> 16;
    uintptr_t pmap = (fw >= 0x0100 && fw <= 0x0102) ? 0x2c0 : fw <= 0x0550 ? 0x2e0 : 0x2e8;
    uint64_t paging[2];
    if (!vm || kernel_copyout(vm + pmap + 32, paging, sizeof(paging)) || !paging[1] || paging[0] <= paging[1])
        return -1;
    uint64_t dmap = paging[0] - paging[1];
    const unsigned char *p = data;
    while (size)
    {
        uint64_t table = paging[1] & 0x000ffffffffff000ULL, physical = 0, limit = 0;
        for (int shift = 39; shift >= 12; shift -= 9)
        {
            uint64_t entry = kernel_getlong(dmap + table + ((address >> shift) & 511) * 8);
            if (!(entry & 1))
                return -1;
            if ((entry & 128) || shift == 12)
            {
                uint64_t mask = (1ULL << shift) - 1;
                physical = (entry & (((1ULL << 52) - 1) & ~mask)) | (address & mask);
                limit = (physical | mask) + 1;
                break;
            }
            table = entry & 0x000ffffffffff000ULL;
        }
        size_t n = limit - physical < size ? limit - physical : size;
        if (!n || kernel_copyin(p, dmap + physical, n))
            return -1;
        address += n;
        p += n;
        size -= n;
    }
    return 0;
}
