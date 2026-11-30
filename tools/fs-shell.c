#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "filesystem.h"
#include "duplication.h"
#include "recovery.h"

static Disk *disk;
static Volume *v;
static const char *path = "fs_demo.img";

static int find_slot(const Volume *vol, const char *name)
{
    DentryTable dt;
    fs_load_dentries(&vol->live, &dt);
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (dt.entries[i].used && strcmp(dt.entries[i].name, name) == 0)
            return (int)dt.entries[i].inode_slot;
    }
    return -1;
}

static void mount_or_format(void)
{
    int existed = 0;
    disk = filedisk_open(path, &existed);
    if (!disk) { perror(path); exit(1); }

    MountInfo mi;
    int r = existed ? rec_mount_ex(disk, &v, 0, &mi) : -1;
    if (r < 0) {
        v = rec_format(disk);
        printf("formatted new volume on %s\n", path);
        return;
    }
    printf("mounted %s (gen = %llu)\n", path, (unsigned long long)v->generation);
}

static void cmd_ls(void)
{
    DentryTable dt;
    InodeTable it;
    fs_load_dentries(&v->live, &dt);
    fs_load_inodes(&v->live, &it);

    int count = 0;
    for (int i = 0; i < MAXDENTRIES; i++) {
        if (!dt.entries[i].used) continue;
        uint32_t s = dt.entries[i].inode_slot;
        printf("  ino %-4u  %6u B  nlink=%u  %s\n",
               it.entries[s].ino, it.entries[s].size,
               it.entries[s].nlink, dt.entries[i].name);
        count++;
    }
    if (!count) puts("  nothing here");
}

static void cmd_cat(const char *name)
{
    int fd = bfopen(v, name, BF_O_RDONLY);
    if (fd < 0) { printf("no file: %s\n", name); return; }
    static char buf[MAXFILESIZE + 1];
    ssize_t n = bfread(fd, buf, MAXFILESIZE);
    bfclose(fd);
    buf[n > 0 ? n : 0] = '\0';
    printf("%s\n", buf);
}

static void cmd_blocks(const char *name)
{
    int slot = find_slot(v, name);
    if (slot < 0) { printf("no such file: %s\n", name); return; }

    InodeTable it;
    fs_load_inodes(&v->live, &it);
    printf("%s (ino %u, %u bytes)\n", name, it.entries[slot].ino, it.entries[slot].size);

    for (uint32_t k = 0; k < PAGEPERFILE; k++) {
        uint32_t b = cowtree_get(&v->live, fs_file_page((uint32_t)slot, k));
        if (b) {
            uint32_t refs = alloc_refs(v->alloc, b);
            printf("  page %2u -> block %4u   refs %u%s\n",
                   k, b, refs, refs > 1 ? "  (shared)" : "");
        }
    }
}

static void help(void)
{
    puts(
    "POSIX filesystem (bf*)\n"
    "  ls = list files (ino, size, nlink, name)\n"
    "  write <file> <text...> = create,truncate, write (bfcreat + bfwrite)\n"
    "  append <file> <text...> = append text \n"
    "  seekwrite <file> <off> <txt> = overwrite at offset (bflseek)\n"
    "  fill <file> <kb> <char> = write <kb> KiB (multi-page test)\n"
    "  cat <file> = read whole file (bfopen + bfread)\n"
    "  mv <old> <new> = rename file (bfrename)\n"
    "  rm <file> = unlink file (bfunlink)\n"
    "open descriptors\n"
    "  open <file> = open RW, print fd\n"
    "  seek <fd> <offset> = bflseek(fd, offset, BF_SEEK_SET)\n"
    "  read <fd> = bfread from current offset\n"
    "  close <fd> = bfclose(fd)\n"
    "reflink duplication\n"
    "  cp <src> <dst> = zero-copy reflink (dup_copy_file)\n"
    "  blocks <file> = inspect physical blocks & refcounts\n"
    "volume\n"
    "  info  = block usage & CoW stats\n"
    "  check = verify allocator refcounts (vol_check)\n"
    "  commit = persist state\n"
    "  crash = exit without committing\n"
    "  exit  = commit and quit");
}

int main(int argc, char **argv)
{
    if (argc > 1) path = argv[1];
    mount_or_format();
    puts("posix btrfs shell - type `help`");

    char line[4096];
    for (;;) {
        printf("btrfs> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        line[strcspn(line, "\r\n")] = '\0';

        char *cmd = strtok(line, " ");
        if (!cmd) continue;
        char *a1 = strtok(NULL, " ");
        char *rest = strtok(NULL, "");

        if (!strcmp(cmd, "help")) help();
        else if (!strcmp(cmd, "ls")) cmd_ls();
        else if (!strcmp(cmd, "write") && a1) {
            const char *txt = rest ? rest : "";
            int fd = bfcreat(v, a1, 0644);
            if (fd < 0) { puts("write failed"); continue; }
            ssize_t n = bfwrite(fd, txt, strlen(txt));
            bfclose(fd);
            printf("wrote %zd byte(s) to %s\n", n, a1);
        }
        else if (!strcmp(cmd, "append") && a1) {
            const char *txt = rest ? rest : "";
            int fd = bfopen(v, a1, BF_O_WRONLY | BF_O_CREAT | BF_O_APPEND);
            if (fd < 0) { puts("append failed"); continue; }
            ssize_t n = bfwrite(fd, txt, strlen(txt));
            bfclose(fd);
            printf("appended %zd byte(s) to %s\n", n, a1);
        }
        else if (!strcmp(cmd, "seekwrite") && a1 && rest) {
            char *off_s = strtok(rest, " ");
            char *txt = strtok(NULL, "");
            if (!off_s || !txt) { puts("usage: seekwrite <file> <off> <text>"); continue; }
            int fd = bfopen(v, a1, BF_O_RDWR);
            if (fd < 0 || bflseek(fd, atoi(off_s), BF_SEEK_SET) < 0) {
                if (fd >= 0) bfclose(fd);
                puts("seekwrite failed");
                continue;
            }
            ssize_t n = bfwrite(fd, txt, strlen(txt));
            bfclose(fd);
            printf("wrote %zd byte(s) at offset %d in %s\n", n, atoi(off_s), a1);
        }
        else if (!strcmp(cmd, "fill") && a1 && rest) {
            char *kb_s = strtok(rest, " ");
            char *ch_s = strtok(NULL, " ");
            int kb = kb_s ? atoi(kb_s) : 0;
            if (kb <= 0 || (uint32_t)kb * 1024 > MAXFILESIZE) {
                puts("size must be 1..64 KiB");
                continue;
            }
            size_t len = (size_t)kb * 1024;
            char *buf = malloc(len);
            memset(buf, ch_s ? ch_s[0] : 'A', len);
            int fd = bfcreat(v, a1, 0644);
            ssize_t n = (fd >= 0) ? bfwrite(fd, buf, len) : -1;
            if (fd >= 0) bfclose(fd);
            free(buf);
            printf("wrote %zd byte(s) (%d page(s)) to %s\n", n, kb / 4, a1);
        }
        else if (!strcmp(cmd, "cat") && a1) cmd_cat(a1);
        else if (!strcmp(cmd, "mv") && a1 && rest)
            puts(bfrename(v, a1, strtok(rest, " ")) ? "rename failed" : "renamed");
        else if (!strcmp(cmd, "rm") && a1)
            puts(bfunlink(v, a1) ? "no such file" : "deleted");
        else if (!strcmp(cmd, "cp") && a1 && rest) {
            char *dst = strtok(rest, " ");
            unsigned long before = alloc_used(v->alloc);
            if (!dst || dup_copy_file(v, a1, dst)) puts("copy failed");
            else printf("reflinked %s -> %s (0 data blocks copied, %ld metadata block(s))\n",
                        a1, dst, (long)alloc_used(v->alloc) - (long)before);
        }
        else if (!strcmp(cmd, "blocks") && a1) cmd_blocks(a1);
        else if (!strcmp(cmd, "open") && a1) {
            int fd = bfopen(v, a1, BF_O_RDWR);
            if (fd < 0) puts("open failed");
            else printf("opened %s -> fd %d\n", a1, fd);
        }
        else if (!strcmp(cmd, "seek") && a1 && rest) {
            int32_t pos = bflseek(atoi(a1), atoi(rest), BF_SEEK_SET);
            if (pos < 0) puts("seek failed");
            else printf("fd %d offset -> %d\n", atoi(a1), pos);
        }
        else if (!strcmp(cmd, "read") && a1) {
            static char buf[MAXFILESIZE + 1];
            ssize_t n = bfread(atoi(a1), buf, MAXFILESIZE);
            if (n < 0) { puts("read failed"); continue; }
            buf[n] = '\0';
            printf("fd %d (%zd B): %s\n", atoi(a1), n, buf);
        }
        else if (!strcmp(cmd, "close") && a1)
            puts(bfclose(atoi(a1)) ? "bad fd" : "closed");
        else if (!strcmp(cmd, "info")) {
            printf("blocks in use           : %u / %u\n", alloc_used(v->alloc), NBLOCKS - FIRST_FREE);
            printf("nodes copied / in place : %lu / %lu\n", cowtree_copies, cowtree_inplace);
        }
        else if (!strcmp(cmd, "check")) {
            int bad = vol_check(v);
            printf(bad ? "check: %d refcount mismatch(es)\n" : "check: OK, every refcount matches\n", bad);
        }
        else if (!strcmp(cmd, "commit")) {
            rec_commit(v);
            printf("committed generation %llu\n", (unsigned long long)v->generation);
        }
        else if (!strcmp(cmd, "crash")) {
            puts("*** simulated crash ***");
            exit(0);
        }
        else if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) break;
        else puts("unknown command (try `help`)");
    }

    rec_commit(v);
    vol_free(v);
    disk_destroy(disk);
    return 0;
}