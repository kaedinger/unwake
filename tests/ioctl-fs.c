// ioctl-fs.c - a stand-in for shfs that says who sent it an ioctl (integration test only).
// An empty folder; an ioctl on it of type 0xe0 (shfs's) answers, by its number:
//   1: the caller's user, 2: its group, 3: 1 if group 4242 is among its other groups, else 0.
// Usage: ioctl-fs <mountpoint>   (stays in the foreground)
#define FUSE_USE_VERSION 317
#include <fuse_lowlevel.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

static void fs_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    (void)fi;
    if (ino != FUSE_ROOT_ID) { fuse_reply_err(req, ENOENT); return; }
    struct stat st;
    memset(&st, 0, sizeof st);
    st.st_ino = ino; st.st_mode = S_IFDIR | 0755; st.st_nlink = 2;
    fuse_reply_attr(req, &st, 0);
}

static void fs_lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    (void)parent; (void)name;
    fuse_reply_err(req, ENOENT);
}

static void fs_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi) {
    (void)ino;
    fuse_reply_open(req, fi);
}

static void fs_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off, struct fuse_file_info* fi) {
    (void)ino; (void)size; (void)off; (void)fi;
    fuse_reply_buf(req, NULL, 0);
}

static void fs_ioctl(fuse_req_t req, fuse_ino_t ino, unsigned int cmd, void* arg, struct fuse_file_info* fi,
                     unsigned flags, const void* in, size_t in_sz, size_t out_sz) {
    (void)ino; (void)arg; (void)fi; (void)flags; (void)in; (void)in_sz; (void)out_sz;
    if (_IOC_TYPE(cmd) != 0xe0) { fuse_reply_err(req, ENOTTY); return; }
    const struct fuse_ctx* c = fuse_req_ctx(req);
    int r = -1;
    if (_IOC_NR(cmd) == 1) r = (int)c->uid;
    else if (_IOC_NR(cmd) == 2) r = (int)c->gid;
    else if (_IOC_NR(cmd) == 3) {
        gid_t g[64];
        int n = fuse_req_getgroups(req, 64, g);
        r = 0;
        for (int i = 0; i < n && i < 64; i++) if (g[i] == 4242) r = 1;
    }
    if (r < 0) { fuse_reply_err(req, ENOTTY); return; }
    fuse_reply_ioctl(req, r, NULL, 0);
}

static const struct fuse_lowlevel_ops ops = {
    .lookup = fs_lookup, .getattr = fs_getattr, .opendir = fs_opendir, .readdir = fs_readdir, .ioctl = fs_ioctl,
};

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    char* av[] = {argv[0], "-o", "allow_other,fsname=ioctlfs", NULL};
    struct fuse_args args = FUSE_ARGS_INIT(3, av);
    struct fuse_session* se = fuse_session_new(&args, &ops, sizeof ops, NULL);
    if (!se || fuse_session_mount(se, argv[1]) != 0) return 1;
    int r = fuse_session_loop(se);
    fuse_session_unmount(se);
    fuse_session_destroy(se);
    return r ? 1 : 0;
}
