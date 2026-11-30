/* btrfs-shell - an interactive shell over a file-backed toy btrfs.
 *   ./build/btrfs-shell [disk.img]
 * Type `help` for commands. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs.h"
#include "checkpoint.h"
#include "duplication.h"
#include "recovery.h"

static Disk *disk;
static Volume *v;
static const char *path;
static int auto_keep;          /* > 0: take an AUTO checkpoint on every commit */

static void help(void)
{
    puts(
    "files\n"
    "  ls                          list files (inode, size, name)\n"
    "  write <file> <text...>      create/overwrite a file with text\n"
    "  append <file> <text...>     append text (bfopen O_APPEND + bfwrite)\n"
    "  mv <old> <new>              rename a file (bfrename)\n"
    "  fill <file> <kb> <char>     write a <kb> KiB file of one character\n"
    "  cat <file>                  print a file\n"
    "  rm <file>                   delete a file\n"
    "  blocks <file>               show each page's block and refcount\n"
    "checkpointing   (<ckpt> = a name or an id)\n"
    "  checkpoint <name>           MANUAL checkpoint (0 blocks copied)\n"
    "  auto <keep>                 AUTO checkpoint on every commit, keep newest <keep>\n"
    "  auto off                    stop taking AUTO checkpoints\n"
    "  pre                         PRE checkpoint before an operation (prints id)\n"
    "  post <pre-id>               POST checkpoint after it, linked to the PRE\n"
    "  undo <pre-id>               roll back to the PRE of a pre/post pair\n"
    "  diff <ckpt> [<ckpt>]        files changed between checkpoints (or vs live)\n"
    "  checkpoints                 list checkpoints, newest = 1 back\n"
    "  rollback <N>                roll back to the checkpoint N back\n"
    "  rollback-to <name>          roll back to a named checkpoint\n"
    "  rollback-drop <N>           roll back N and delete newer checkpoints\n"
    "  ckpt-ls <name>              list files inside a checkpoint\n"
    "  ckpt-cat <name> <file>      print a file as it was in a checkpoint\n"
    "  ckpt-rm <ckpt>              delete a checkpoint\n"
    "  ckpt-rm-kind <kind>         delete all manual/auto/pre/post checkpoints\n"
    "duplication\n"
    "  cp <src> <dst>              reflink copy: shares data blocks\n"
    "recovery\n"
    "  commit                      make the current state durable\n"
    "  crash                       quit WITHOUT committing (simulated power loss)\n"
    "  corrupt-sb                  scribble over the primary superblock\n"
    "  exit                        commit and quit\n"
    "other\n"
    "  info                        superblock, space and copy statistics\n"
    "  check                       verify every refcount (fsck)\n"
    "  format                      wipe and create an empty filesystem");
}

static void info(void)
{
    printf("generation (last commit) : %llu\n", (unsigned long long)v->generation);
    printf("superblock slot          : %u\n", v->sb_slot);
    printf("live root block          : %u (refs %u)\n", v->live.root,
           v->live.root ? alloc_refs(v->alloc, v->live.root) : 0);
    printf("blocks in use            : %u of %u\n", alloc_used(v->alloc), NBLOCKS - FIRST_FREE);
    printf("nodes copied / in place  : %lu / %lu\n", cowtree_copies, cowtree_inplace);
    printf("disk reads / writes      : %lu / %lu\n", disk->reads, disk->writes);
}

static void ls_tree(const CowTree *t)
{
    FsEntry list[MAXDENTRIES];
    int n = fs_list(t, list);
    if (!n) puts("(empty)");
    for (int i = 0; i < n; i++)
        printf("  ino %u  %6u B  %s\n", list[i].inode.ino, list[i].inode.size, list[i].name);
}

static void cat_tree(const CowTree *t, const char *name)
{
    static char buf[MAX_FILE_SIZE + 1];
    long n = fs_read(t, name, buf, MAX_FILE_SIZE);
    if (n < 0) { printf("no such file: %s\n", name); return; }
    buf[n] = 0;
    if (n > 300) printf("%.300s... (%ld bytes)\n", buf, n);
    else         printf("%s\n", buf);
}

static void show_blocks(const char *name)
{
    FsEntry ino;
    int slot = fs_lookup(&v->live, name, &ino);
    if (slot < 0) { printf("no such file: %s\n", name); return; }
    printf("%s (ino %u, %u bytes)\n", ino.name, ino.inode.ino, ino.inode.size);
    for (int k = 0; k < PAGES_PER_FILE; k++) {
        uint32_t b = cowtree_get(&v->live, fs_data_page(slot, k));
        if (b) printf("  page %2d -> block %4u   refs %u%s\n", k, b,
                      alloc_refs(v->alloc, b), alloc_refs(v->alloc, b) > 1 ? "  (shared)" : "");
    }
}

static void list_ckpts(void)
{
    RootEntry l[MAX_CKPT];
    int n = ckpt_list(v, l);
    if (!n) { puts("(no checkpoints)"); return; }
    puts("  back  id  kind    gen  name          pair");
    for (int i = 0; i < n; i++) {
        printf("  %4d  %2u  %-6s  %3llu  %-12s", i + 1, l[i].id, ckpt_kind_name(l[i].kind),
               (unsigned long long)l[i].generation, l[i].name);
        if (l[i].pair) printf("  %s %u", l[i].kind == CKPT_PRE ? "-> post" : "<- pre", l[i].pair);
        putchar('\n');
    }
}

static void print_diff(const char *file, int change, void *ctx)
{
    (void)ctx;
    static const char *what[] = { "+ added   ", "- removed ", "~ modified" };
    printf("  %s %s\n", what[change], file);
}

static void do_commit(void)
{
    if (auto_keep > 0) {
        int id = ckpt_auto(v, auto_keep);
        if (id > 0) printf("AUTO checkpoint %d taken\n", id);
    }
    rec_commit(v);
    printf("committed generation %llu\n", (unsigned long long)v->generation);
}

static void mount_or_format(void)
{
    int existed;
    disk = filedisk_open(path, &existed);
    if (!disk) { perror(path); exit(1); }
    int r = existed ? rec_mount(disk, &v) : -1;
    if (r < 0) {
        v = rec_format(disk);
        printf("formatted new filesystem on %s\n", path);
    } else {
        printf("mounted %s: generation %llu from the %s superblock\n", path,
               (unsigned long long)v->generation, r == 0 ? "primary" : "MIRROR");
    }
}

int main(int argc, char **argv)
{
    path = argc > 1 ? argv[1] : "disk.img";
    mount_or_format();
    puts("toy btrfs shell - type `help`");

    char line[4096];
    for (;;) {
        printf("btrfs> ");
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        line[strcspn(line, "\n")] = 0;
        char *cmd = strtok(line, " ");
        if (!cmd) continue;
        char *a1 = strtok(NULL, " ");
        char *rest = strtok(NULL, "");           /* rest of the line */
        char *a2 = rest;

        if (!strcmp(cmd, "help")) help();
        else if (!strcmp(cmd, "ls")) ls_tree(&v->live);
        else if (!strcmp(cmd, "write") && a1) {
            const char *text = rest ? rest : "";
            int n = fs_write(v, a1, text, (uint32_t)strlen(text));
            if (n < 0) puts("write failed (name too long, too big, or 15 files)");
            else printf("wrote %s: %d new data block(s)\n", a1, n);
        }
        else if (!strcmp(cmd, "fill") && a1 && a2) {
            int kb = atoi(strtok(a2, " "));
            char *c = strtok(NULL, " ");
            if (kb <= 0 || (uint32_t)kb * 1024 > MAX_FILE_SIZE) { puts("size must be 1..64 KiB"); continue; }
            char *buf = malloc((size_t)kb * 1024);
            memset(buf, c ? c[0] : 'x', (size_t)kb * 1024);
            int n = fs_write(v, a1, buf, (uint32_t)kb * 1024);
            free(buf);
            printf("wrote %s: %d new data block(s)\n", a1, n);
        }
        else if (!strcmp(cmd, "cat") && a1) cat_tree(&v->live, a1);
        else if (!strcmp(cmd, "rm") && a1) puts(fs_delete(v, a1) ? "no such file" : "deleted");
        else if (!strcmp(cmd, "blocks") && a1) show_blocks(a1);
        else if (!strcmp(cmd, "checkpoint") && a1) {
            unsigned long before = disk->writes;
            if (ckpt_create(v, a1) < 0) puts("failed (exists, numeric/reserved name, or 16 already)");
            else printf("checkpoint '%s' created (%lu blocks copied)\n", a1, disk->writes - before);
        }
        else if (!strcmp(cmd, "checkpoints")) list_ckpts();
        else if (!strcmp(cmd, "rollback") && a1) {
            if (ckpt_rollback_back(v, atoi(a1), 1)) puts("no such checkpoint");
            else printf("live filesystem is now checkpoint %d back\n", atoi(a1));
        }
        else if (!strcmp(cmd, "rollback-drop") && a1) {
            if (ckpt_rollback_back(v, atoi(a1), 0)) puts("no such checkpoint");
            else printf("live filesystem is now checkpoint %d back; newer checkpoints deleted\n", atoi(a1));
        }
        else if (!strcmp(cmd, "rollback-to") && a1)
            puts(ckpt_rollback(v, a1, 1) ? "no such checkpoint" : "rolled back");
        else if (!strcmp(cmd, "ckpt-ls") && a1) {
            CowTree t;
            if (ckpt_read(v, a1, &t)) puts("no such checkpoint"); else ls_tree(&t);
        }
        else if (!strcmp(cmd, "ckpt-cat") && a1 && a2) {
            CowTree t;
            if (ckpt_read(v, a1, &t)) puts("no such checkpoint"); else cat_tree(&t, a2);
        }
        else if (!strcmp(cmd, "ckpt-rm") && a1) puts(ckpt_delete(v, a1) ? "no such checkpoint" : "deleted");
        else if (!strcmp(cmd, "ckpt-rm-kind") && a1) {
            int k = -1;
            for (int i = 0; i < 4; i++) if (!strcmp(a1, ckpt_kind_name((uint32_t)i))) k = i;
            if (k < 0) puts("kind is manual, auto, pre or post");
            else printf("deleted %d %s checkpoint(s)\n", ckpt_delete_kind(v, (CkptKind)k), a1);
        }
        else if (!strcmp(cmd, "auto") && a1) {
            auto_keep = strcmp(a1, "off") ? atoi(a1) : 0;
            if (auto_keep > 0) printf("AUTO checkpoint on every commit, keeping the newest %d\n", auto_keep);
            else puts("AUTO checkpoints off");
        }
        else if (!strcmp(cmd, "pre")) {
            int id = ckpt_pre(v);
            if (id < 0) puts("checkpoint table full");
            else printf("PRE checkpoint %d taken; run your operation, then `post %d`\n", id, id);
        }
        else if (!strcmp(cmd, "post") && a1) {
            int id = ckpt_post(v, atoi(a1));
            if (id < 0) puts("no unpaired PRE checkpoint with that id");
            else printf("POST checkpoint %d taken (pair %s..%d). changes:\n", id, a1, id);
            if (id > 0) {
                char post_s[12];
                snprintf(post_s, sizeof post_s, "%d", id);
                if (ckpt_diff(v, a1, post_s, print_diff, NULL) == 0) puts("  (none)");
            }
        }
        else if (!strcmp(cmd, "undo") && a1)
            puts(ckpt_undo(v, atoi(a1)) ? "no PRE checkpoint with that id" : "operation undone (live = PRE checkpoint)");
        else if (!strcmp(cmd, "diff") && a1) {
            int n = ckpt_diff(v, a1, a2 ? strtok(a2, " ") : NULL, print_diff, NULL);
            if (n < 0) puts("no such checkpoint");
            else if (n == 0) puts("  (no differences)");
        }
        else if (!strcmp(cmd, "append") && a1) {
            const char *text = rest ? rest : "";
            int fd = bfopen(v, a1, BF_O_WRONLY | BF_O_CREAT | BF_O_APPEND);
            if (fd < 0) { puts("append failed"); continue; }
            long n = (long)bfwrite(fd, text, strlen(text));
            bfclose(fd);
            printf("appended %ld byte(s) to %s\n", n, a1);
        }
        else if (!strcmp(cmd, "mv") && a1 && a2)
            puts(bfrename(v, a1, strtok(a2, " ")) ? "rename failed" : "renamed");
        else if (!strcmp(cmd, "cp") && a1 && a2) {
            unsigned long before = alloc_used(v->alloc);
            if (dup_copy_file(v, a1, a2)) puts("copy failed");
            else printf("reflinked %s -> %s (0 data blocks copied, %ld new metadata blocks)\n", a1, a2,
                        (long)alloc_used(v->alloc) - (long)before);
        }
        else if (!strcmp(cmd, "commit")) do_commit();
        else if (!strcmp(cmd, "crash")) { puts("*** simulated crash: nothing since the last commit is saved ***"); exit(0); }
        else if (!strcmp(cmd, "corrupt-sb")) {
            uint8_t junk[BLOCK_SIZE];
            memset(junk, 0xAB, sizeof junk);
            disk_write(disk, SB_PRIMARY, junk);
            disk_flush(disk);
            puts("primary superblock overwritten with garbage");
        }
        else if (!strcmp(cmd, "info")) info();
        else if (!strcmp(cmd, "check")) {
            int bad = vol_check(v);
            printf(bad ? "check: %d block(s) with wrong refcount\n" : "check: OK, every refcount matches\n", bad);
        }
        else if (!strcmp(cmd, "format")) {
            vol_free(v);
            v = rec_format(disk);
            puts("formatted");
        }
        else if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) break;
        else puts("unknown command or missing argument (try `help`)");
    }
    do_commit();
    puts("bye");
    vol_free(v);
    disk_destroy(disk);
    return 0;
}
