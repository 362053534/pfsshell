#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <wchar.h>
#else
#include <time.h>
#endif

#include "util.h"
#include "iomanX_port.h"
#include "hl.h"

unsigned int total_sectors = 0;

#define PUT_BUFFER_SIZE (256 * 1024)
#define PUT_PROGRESS_INTERVAL_MS 1000
#define PUT_PROGRESS_PREFIX "__PFS_PROGRESS__:"

static unsigned long long get_progress_time_ms(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (unsigned long long)now.tv_sec * 1000ULL +
           (unsigned long long)now.tv_nsec / 1000000ULL;
#endif
}

#ifdef _WIN32
/* 本工具链约定：shell 入参中的路径/PFS 名均为 UTF-8 字节；再转为宽字符调用 Win32。 */
static wchar_t *mb_to_wide(const char *value, UINT codePage)
{
    int length = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, value, -1, NULL, 0);
    if (length == 0)
        length = MultiByteToWideChar(codePage, 0, value, -1, NULL, 0);
    if (length == 0)
        return NULL;

    wchar_t *wide = malloc((size_t)length * sizeof(wchar_t));
    if (!wide)
        return NULL;
    if (MultiByteToWideChar(codePage, 0, value, -1, wide, length) == 0) {
        free(wide);
        return NULL;
    }
    return wide;
}

static wchar_t *utf8_to_wide(const char *value)
{
    return mb_to_wide(value, CP_UTF8);
}

static char *wide_to_utf8(const wchar_t *value)
{
    int length = WideCharToMultiByte(CP_UTF8, 0, value, -1, NULL, 0, NULL, NULL);
    if (length == 0)
        return NULL;

    char *utf8 = malloc((size_t)length);
    if (!utf8)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, length, NULL, NULL) == 0) {
        free(utf8);
        return NULL;
    }
    return utf8;
}

static int is_windows_abs_path(const char *path)
{
    if (path == NULL || path[0] == '\0')
        return 0;
    if (path[0] == '\\' && path[1] == '\\')
        return 1; /* UNC */
    if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':')
        return 1;
    return 0;
}

static const char *path_basename_bytes(const char *path)
{
    const char *slash = strrchr(path, '\\');
    const char *slash_fwd = strrchr(path, '/');
    if (slash_fwd != NULL && (slash == NULL || slash_fwd > slash))
        slash = slash_fwd;
    return (slash != NULL) ? (slash + 1) : path;
}
#endif

typedef struct
{
    int setup;
    char mount_point[256];
    int mount;
    char path[256]; /* "/" when root; not `/'-terminated */
} context_t;

enum requirements {
    no_req = 0,
    need_device = 1,    /* device should be selected */
    need_no_device = 2, /* device should not be selected */
    need_mount = 4,     /* partition should be mounted */
    need_no_mount = 8,  /* partition should not be mounted */
};
static int check_requirements(context_t *ctx, enum requirements req)
{
    if ((req & need_device) && !ctx->setup) {
        fputs("(!) No device selected; use `device' command.\n", stderr);
        return (0);
    }
    if ((req & need_no_device) && ctx->setup) {
        fputs("(!) Device already selected; restart first.\n", stderr);
        return (0);
    }
    if ((req & need_mount) && !ctx->mount) {
        fputs("(!) No partition mounted; use `mount' command.\n", stderr);
        return (0);
    }
    if ((req & need_no_mount) && ctx->mount) {
        fputs("(!) Partition already mounted; use `umount' first.\n", stderr);
        return (0);
    }
    return (1);
}

#ifdef NEED_GETLINE
/* Windows 无原生 getline；此前 realloc 后未修正写指针，长命令行会堆损坏。 */
ssize_t getline(char **lineptr, size_t *n, FILE *stream)
{
    char *bufptr;
    char *p;
    size_t size;
    int c;

    if (lineptr == NULL || stream == NULL || n == NULL)
        return -1;

    bufptr = *lineptr;
    size = *n;

    c = fgetc(stream);
    if (c == EOF)
        return -1;

    if (bufptr == NULL) {
        size = 256;
        bufptr = malloc(size);
        if (bufptr == NULL)
            return -1;
        *lineptr = bufptr;
        *n = size;
    }
    p = bufptr;
    while (c != EOF) {
        /* 预留当前字节与结尾 NUL */
        if ((size_t)(p - bufptr) + 2 > size) {
            size_t offset = (size_t)(p - bufptr);
            size_t new_size = size + 256;
            char *new_buf = realloc(bufptr, new_size);
            if (new_buf == NULL)
                return -1;
            bufptr = new_buf;
            size = new_size;
            p = bufptr + offset;
            *lineptr = bufptr;
            *n = size;
        }
        *p++ = (char)c;
        if (c == '\n')
            break;
        c = fgetc(stream);
    }

    *p = '\0';
    return (ssize_t)(p - bufptr);
}
#endif

static int shell_loop(FILE *in, FILE *out, FILE *err,
                      int (*process)(void *data, int argc, char *argv[]),
                      void *data)
{

    char prompt[256] = {"> "};
    char *line = NULL;
    size_t len = 0;

    /* APA_NATIVE_SESSION_V1 */
    const char *session = getenv("APA_NATIVE_SESSION");
    if (session && *session) {
        fprintf(out, "\n__APA_NATIVE_SESSION_V1__%s:READY\n", session);
        fflush(out);
    }
    while (true) {
        fputs(prompt, err);
        int result = getline(&line, &len, stdin);
        if (result < 0 || !strncmp(line, "exit", 4) || !strncmp(line, "quit", 4) || !strncmp(line, "bye", 3)) {
            break;
        }
        char *tokens[256];
        size_t count;
        result = parse_line(line, &tokens, &count);
        if (result >= 0) {
            errno = 0; /* reset */
            result = (*process)(data, count, tokens);
            if (result != 0) { /* probably operation has failed */
                fprintf(err, "(!) Exit code is %d", result);
                if (errno != 0)
                    fprintf(err, "; errno %d (%s).\n", errno, strerror(-errno));
                else
                    fprintf(err, ".\n");
            }
        } else
            fputs("(!) Unable to parse command line.\n", err);

        if (session && *session) {
            fflush(err);
            fflush(out);
            fprintf(out, "\n__APA_NATIVE_SESSION_V1__%s:%d\n", session, result);
            fflush(out);
        }

        /* update prompt */
        context_t *ctx = (context_t *)data;
        if (ctx->setup) {
            if (ctx->mount)
                sprintf(prompt, "%s:%s# ", strchr(ctx->mount_point, ':') + 1, ctx->path);
            else
                sprintf(prompt, "# ");
        }
    }
    return (0);
}

static int do_lcd(context_t *ctx, int argc, char *argv[])
{
    if (argc == 1) { /* display local working dir */
#ifdef _WIN32
        wchar_t wide_path[32768];
        if (_wgetcwd(wide_path, sizeof(wide_path) / sizeof(wide_path[0]))) {
            char *path = wide_to_utf8(wide_path);
            if (path) {
                printf("%s\n", path);
                free(path);
                return (0);
            }
        }
#else
        char buf[256];
        if (getcwd(buf, sizeof(buf))) {
            printf("%s\n", buf);
            return (0);
        }
#endif
        return (-1);
    } else {
        /* chdir would set errno on error */
#ifdef _WIN32
        wchar_t *path = utf8_to_wide(argv[1]);
        if (!path) {
            errno = EINVAL;
            return (-1);
        }
        int result = _wchdir(path);
        free(path);
        return (result);
#else
        return (chdir(argv[1]));
#endif
    }
}
static int do_df(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    if (!ctx->mount) { /* not mounted */
        strcpy(tmp, "hdd0:");
        unsigned int used_sectors = 0;
        int result;
        iox_dirent_t dirent;
        int dh = iomanX_dopen(tmp);
        if (dh < 0) {
            fprintf(stderr, "(!) Unable to open %s: %s.\n", tmp, strerror(-dh));
            return (dh);
        }
        while ((result = iomanX_dread(dh, &dirent)) && result != -1) {
            if (dirent.stat.mode != 0x0000 && dirent.stat.attr == 0) {
                used_sectors += dirent.stat.private_1;
            }
        }
        iomanX_close(dh);
        unsigned int free_sectors = total_sectors + 1 - used_sectors;

        printf("Device                               Size    Used   Avail Capacity\n");
        printf("%s                             %4uGiB %4uGiB %4uGiB   %3u%%\n",
               tmp,
               (total_sectors + 1) / (2048 * 1024),
               used_sectors / (2048 * 1024),
               free_sectors / (2048 * 1024),
               (used_sectors * 100) / (total_sectors + 1));
    } else { /* mounted ctx->mount*/
        iox_stat_t stat;
        int dh = iomanX_getstat(ctx->mount_point, &stat);
        if (dh < 0) {
            fprintf(stderr, "(!) Unable to get stats for %s: %s.\n", ctx->mount_point, strerror(-dh));
            return (dh);
        }
        unsigned int total_pfs_sectors = stat.private_1 - stat.private_0 * 4 - 4 * 1024 * 2; /* 4 MiB for main header, 2 KiB for each subpartition */

        strcpy(tmp, "pfs0:");
        unsigned int frsize = iomanX_devctl(tmp, PDIOC_ZONESZ, NULL, 0, NULL, 0);
        unsigned int bavail = iomanX_devctl(tmp, PDIOC_ZONEFREE, NULL, 0, NULL, 0);
        unsigned int free_sectors = frsize * bavail / 512; /* 512 bytes per sector */
        printf("Device                               Size    Used   Avail Capacity\n");
        if (total_pfs_sectors / 2048 < 10000) {
            printf("%32s  %4uMiB %4uMiB %4uMiB   %3u%%\n",
                   ctx->mount_point + 5,
                   total_pfs_sectors / 2048,
                   (total_pfs_sectors - free_sectors) / 2048,
                   free_sectors / 2048,
                   ((total_pfs_sectors - free_sectors) * 100) / total_pfs_sectors);
        } else {
            printf("%32s  %4uGiB %4uGiB %4uGiB   %3u%%\n",
                   ctx->mount_point + 5,
                   total_pfs_sectors / (2048 * 1024),
                   (total_pfs_sectors - free_sectors) / (2048 * 1024),
                   free_sectors / (2048 * 1024),
                   ((total_pfs_sectors - free_sectors) * 100) / total_pfs_sectors);
        }
    }
    return (0);
}

/* where (image of) PS2 HDD is; in fake_sdk/atad.c */
extern void set_atad_device_path(const char *path);

static int do_device(context_t *ctx, int argc, char *argv[])
{
    set_atad_device_path(argv[1]);

    static const char *apa_args[] =
        {
            "ps2hdd.irx",
            NULL};

    /* mandatory */
    int result = _init_apa(1, (char **)apa_args);
    if (result < 0) {
        fprintf(stderr, "(!) init_apa: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }

    static const char *pfs_args[] =
        {
            "pfs.irx",
            "-m", "1",
            "-o", "1",
            "-n", "10",
            NULL};

    /* mandatory */
    result = _init_pfs(7, (char **)pfs_args);
    if (result < 0) {
        fprintf(stderr, "(!) init_pfs: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }

    /* mandatory */
    result = _init_hdlfs(0, NULL);
    if (result < 0) {
        fprintf(stderr, "(!) init_hdlfs: failed with %d (%s)\n", result,
                strerror(-result));
        exit(1);
    }
    ctx->setup = 1;
    total_sectors = iomanX_devctl("hdd0:", HDIOC_TOTALSECTOR, NULL, 0, NULL, 0);
    do_df(ctx, 0, NULL); /* display free space on partition */
    return (0);
}

static int do_initialize(context_t *ctx, int argc, char *argv[])
{
    if (argc == 1) {
        fprintf(stdout, "Use: initialize yes to create APA partitioning.\n");
        return (0);
    } else {
        int result = iomanX_format("hdd0:", NULL, NULL, 0);
        if (result >= 0) {
            result = mkpfs("__net");
            mkpfs("__system");
            mkpfs("__sysconf");
            mkpfs("__common");
        }
        if (result < 0)
            fprintf(stderr, "(!) format: %s.\n", strerror(-result));
        total_sectors = iomanX_devctl("hdd0:", HDIOC_TOTALSECTOR, NULL, 0, NULL, 0);
        do_df(ctx, 0, NULL); /* display free space on partition */
        return (result);
    }
}

/*
static int do_mkpfs(context_t *ctx, int argc, char *argv[])
{
#define PFS_ZONE_SIZE 8192
#define PFS_FRAGMENT 0x00000000
    int format_arg[] = {PFS_ZONE_SIZE, 0x2d66, PFS_FRAGMENT};

    char tmp[256];
    strcpy(tmp, "hdd0:");
    strcat(tmp, argv[1]);
    int result =
        iomanX_format("pfs:", tmp, (void *)&format_arg, sizeof(format_arg));
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}
*/

/* PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR */

static int do_mkpart(context_t *ctx, int arg, char *argv[])
{

    static char *sizesString[13] = {
        "8M",
        "16M",
        "32M",
        "64M",
        "128M",
        "256M",
        "512M",
        "1G",
        "2G",
        "4G",
        "8G",
        "16G",
        "32G",
    };

    static unsigned int sizesMB[13] = {
        8,
        16,
        32,
        64,
        128,
        256,
        512,
        1024,
        2048,
        4096,
        8192,
        16384,
        32768,
    };

    static char *fsType[7] = {
        "MBR",
        "EXT2SWAP",
        "EXT2",
        "REISER",
        "PFS",
        "CFS",
        "HDL",
    };

    unsigned int size_in_mb = 0;

    char tmp[128];
    char openString[32 + 5];
    char part_type[9];
    int i = sizeof(sizesMB) / sizeof(sizesMB[0]);
    int result = -1;
    int partfd = 0;

    sprintf(openString, "hdd0:%s", argv[1]);
    openString[32 + 5 - 1] = '\0';
    partfd = iomanX_open(openString, FIO_O_RDONLY);
    if (partfd != -2) // partition already exists+
    {
        iomanX_close(partfd);
        printf("%s: partition already exists.\n", argv[1]);
        return (-1);
    }

    if (argv[2][strlen(argv[2]) - 1] == 'M') {
        argv[2][strlen(argv[2]) - 1] = '\0';
        size_in_mb = strtoul(argv[2], NULL, 10);
    } else if (argv[2][strlen(argv[2]) - 1] == 'G') {
        argv[2][strlen(argv[2]) - 1] = '\0';
        size_in_mb = strtoul(argv[2], NULL, 10) * 1024;
    } else {
        fprintf(stderr, "%s: Partition size should end with literal M or G.\n", argv[2]);
        return (-1);
    }
    for (size_t j = 0; j < 8; j++) {
        if (j == 7) {
            fprintf(stderr, "%s: wrong fs type. Acceptable fs types: {PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR}.\n", argv[3]);
            return (-1);
        } else if (strcmp(argv[3], fsType[j]) == 0) {
            sprintf(part_type, "%s", fsType[j]);
            break;
        }
    }

    while (result < 0 && i > 0) { // create main partition
        i--;
        if (sizesMB[i] <= size_in_mb) {
            sprintf(tmp, "hdd0:%s,,,%s,%s", argv[1], sizesString[i], part_type);

            partfd = iomanX_open(tmp, FIO_O_RDWR | FIO_O_CREAT);
            if (partfd >= 0) {
                printf("Main partition of %s created.\n", sizesString[i]);
                size_in_mb = size_in_mb - sizesMB[i];
                result = partfd;
            }
        }
    }

    if (i < 0) { // dont create smaller then 128MB Main partition
        fprintf(stderr, "%s: too small partition size.\n", argv[2]);
        return (-1);
    }
    int j = i; // limit sub partition max size
    if (partfd >= 0) {
        while (size_in_mb > 0 && j >= 0) {
            if (sizesMB[j] <= size_in_mb) {
                if (iomanX_ioctl2(partfd, HIOCADDSUB, sizesString[j], strlen(sizesString[j]) + 1, NULL, 0) >= 0) {
                    printf("Sub partition of %s created.\n", sizesString[j]);
                    size_in_mb = size_in_mb - sizesMB[j];
                } else
                    j--;
            } else
                j--;
        }
    }

    /* APA_CREATE_REQUIRE_COMPLETE_V1 */
    if (result >= 0 && size_in_mb != 0) {
        int remove_result;
        (void)iomanX_close(partfd);
        remove_result = iomanX_remove(openString);
        fprintf(stderr, "(!) %s: requested allocation is incomplete (%u MiB remaining); refusing to format.\n", argv[1], size_in_mb);
        if (remove_result < 0) {
            fprintf(stderr, "(!) %s: failed to remove the newly created incomplete partition; stop writes and inspect the APA table.\n", argv[1]);
            return remove_result;
        }
        fprintf(stderr, "(!) %s: newly created incomplete partition removed.\n", argv[1]);
        return -ENOSPC;
    }

    if (result >= 0) {
        (void)iomanX_close(partfd), result = 0;
        if (result >= 0)
            if (strncmp(part_type, "PFS", 3) == 0)
                result = mkpfs(argv[1]);
    }

    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", argv[1], strerror(-result));
    return (result);
}

static int do_ls(context_t *ctx, int argc, char *argv[])
{
    int lsmode = 0;
    if (argc > 1)
        if (!strncmp(argv[1], "-l", 2))
            lsmode = 1;

    if (!ctx->mount) {               /* no mount: list partitions */
        int result = lspart(lsmode); /* in hl.c */
        if (result < 0)
            fprintf(stderr, "(!) lspart: %s.\n", strerror(-result));
        return (result);
    } else { /* list objects in current directory */
        char dir_path[256];
        strcpy(dir_path, "pfs0:");
        strcat(dir_path, ctx->path);
        int dh = iomanX_dopen(dir_path);
        if (dh >= 0) {                    /* dopen successful */
            list_dir_objects(dh, lsmode); /* in hl.c */
            (void)iomanX_close(dh);
            return (0);
        } else {
            fprintf(stderr, "(!) ls: %s\n", strerror(-dh));
            return (dh);
        }
    }
}

static int do_mount(context_t *ctx, int argc, char *argv[])
{
    strcpy(ctx->mount_point, "hdd0:");
    strcat(ctx->mount_point, argv[1]);
    int result = iomanX_mount("pfs0:", ctx->mount_point, 0, NULL, 0);
    if (result >= 0) {
        ctx->mount = 1;
        return (0);
    } else {
        fprintf(stderr, "(!) %s: %s.\n", ctx->mount_point, strerror(-result));
        return (result);
    }
}

static int do_umount(context_t *ctx, int argc, char *argv[])
{
    int result = iomanX_umount("pfs0:");
    if (result >= 0) {
        ctx->mount = 0;
        return (0);
    } else {
        fprintf(stderr, "(!) umount: %s.\n", strerror(-result));
        return (result);
    }
}

static int do_apa_sync(context_t *ctx, int argc, char *argv[])
{
    return iomanX_sync("pfs0:", 0);
}

static int do_pwd(context_t *ctx, int argc, char *argv[])
{
    fprintf(stdout, "%s\n", ctx->path);
    return (0);
}

static int do_cd(context_t *ctx, int argc, char *argv[])
{
    char backup[256];
    strcpy(backup, ctx->path);
    if (!strcmp(argv[1], "/")) /* root */
        strcpy(ctx->path, "/");
    else if (!strcmp(argv[1], "..") || !strcmp(argv[1], "../")) { /* parent */
        char *slash = strrchr(ctx->path, '/');
        if (slash != ctx->path)
            *slash = '\0';
        else
            ctx->path[1] = '\0'; /* return to root dir */
    } else if (argv[1][0] == '/')
        /* absolute */
        strcpy(ctx->path, argv[1]);
    else { /* relative */
        if (strlen(ctx->path) > 1)
            strcat(ctx->path, "/");
        strcat(ctx->path, argv[1]);
    }

    char tmp[256];
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    int result = iomanX_chdir(tmp);
    if (result < 0) { /* error */
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
        strcpy(ctx->path, backup); /* rollback */
    }
    return (result);
}

static int do_mkdir(context_t *ctx, int argc, char *argv[])
{
    char tmp[512];
    if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(argv[1]) >= sizeof(tmp)) {
        fprintf(stderr, "(!) Path too long.\n");
        return (-1);
    }
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_mkdir(tmp, 0777);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rmdir(context_t *ctx, int argc, char *argv[])
{
    char tmp[512];
    if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(argv[1]) >= sizeof(tmp)) {
        fprintf(stderr, "(!) Path too long.\n");
        return (-1);
    }
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_rmdir(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_get(context_t *ctx, int argc, char *argv[])
{
    int result = 0;
    char tmp[512];
    const char *remote_name = argv[1];
    const char *local_spec = (argc >= 3) ? argv[2] : argv[1];

    if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(remote_name) >= sizeof(tmp)) {
        fprintf(stderr, "(!) Path too long.\n");
        return (-1);
    }
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, remote_name);

    int in = iomanX_open(tmp, FIO_O_RDONLY);
    if (in >= 0) {
        int out;
#ifdef _WIN32
        /* 本地路径与 PFS 名均为 UTF-8；单参数 get 时本地文件名即 PFS 名。 */
        wchar_t *local_path = utf8_to_wide(local_spec);
        if (!local_path) {
            errno = EINVAL;
            out = -1;
        } else {
            out = _wopen(local_path, O_CREAT | O_WRONLY | O_TRUNC |
#ifdef O_BINARY
                                      O_BINARY
#else
                                      0
#endif
                         ,
                         0664);
            free(local_path);
        }
#else
        out = open(local_spec, O_CREAT | O_WRONLY | O_TRUNC |
#ifdef O_BINARY
                                    O_BINARY
#else
                                    0
#endif
                       ,
                       0664);
#endif
        if (out != -1) {
            char buf[4096];
            ssize_t len;
            while ((len = iomanX_read(in, buf, sizeof(buf))) > 0) {
                result = write(out, buf, len);
                if (result != len) {
                    perror(local_spec);
                    result = -1;
                    break;
                }
            }
            result = close(out);
        } else
            perror(local_spec), result = -1;
        iomanX_close(in);
    } else
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-in)), result = in;
    return (result);
}

static int do_put(context_t *ctx, int argc, char *argv[])
{
    int result = 0;
    char tmp[512];
    const char *local_spec = argv[1];
    const char *remote_name = (argc >= 3) ? argv[2] : argv[1];
#ifdef _WIN32
    if (argc >= 3)
        remote_name = argv[2]; /* 显式 PFS 名（UTF-8 字节） */
    else if (is_windows_abs_path(argv[1]))
        remote_name = path_basename_bytes(argv[1]);
#endif

    if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(remote_name) >= sizeof(tmp)) {
        fprintf(stderr, "(!) Path too long.\n");
        return (-1);
    }
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, remote_name);

    int in;
#ifdef _WIN32
    wchar_t *local_path = utf8_to_wide(local_spec);
    if (!local_path) {
        errno = EINVAL;
        in = -1;
    } else {
        in = _wopen(local_path, O_RDONLY |
#ifdef O_BINARY
                                       O_BINARY
#else
                                       0
#endif
                    );
        free(local_path);
    }
#else
    in = open(argv[1], O_RDONLY |
#ifdef O_BINARY
                               O_BINARY
#else
                               0
#endif
    );
#endif
    if (in != -1) {
        int out = iomanX_open(tmp, FIO_O_WRONLY | FIO_O_CREAT, 0666);
        if (out >= 0) {
            char *buf = malloc(PUT_BUFFER_SIZE);
            ssize_t len;
            unsigned long long transferred = 0;
            unsigned long long last_progress_ms = get_progress_time_ms();

            if (buf == NULL) {
                fprintf(stderr, "(!) Unable to allocate the put buffer.\n");
                result = -1;
            } else {
                while ((len = read(in, buf, PUT_BUFFER_SIZE)) > 0) {
                    result = iomanX_write(out, buf, len);
                    if (result != len) {
                        if (result < 0)
                            fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
                        else
                            fprintf(stderr, "(!) %s: wrote %d bytes instead of %lu.\n", tmp,
                                    result, (unsigned long)len);
                        result = -1;
                        break;
                    }

                    transferred += (unsigned long long)result;
                    unsigned long long now_ms = get_progress_time_ms();
                    if (now_ms - last_progress_ms >= PUT_PROGRESS_INTERVAL_MS) {
                        printf(PUT_PROGRESS_PREFIX "%llu\n", transferred);
                        fflush(stdout);
                        last_progress_ms = now_ms;
                    }
                }

                free(buf);
            }
            int close_result = iomanX_close(out);
            if (result >= 0)
                result = close_result;
            if (result >= 0) {
                printf(PUT_PROGRESS_PREFIX "%llu\n", transferred);
                fflush(stdout);
            }
        } else
            fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-out)), result = out;
        (void)close(in);
    } else
        perror(local_spec), result = -1;
    return (result);
}

static int do_rm(context_t *ctx, int argc, char *argv[])
{
    char tmp[512];
    if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(argv[1]) >= sizeof(tmp)) {
        fprintf(stderr, "(!) Path too long.\n");
        return (-1);
    }
    strcpy(tmp, "pfs0:");
    strcat(tmp, ctx->path);
    if (tmp[strlen(tmp) - 1] != '/')
        strcat(tmp, "/");
    strcat(tmp, argv[1]);
    int result = iomanX_remove(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rename(context_t *ctx, int argc, char *argv[])
{
    char tmp[512];
    if (!ctx->mount)
        strcpy(tmp, "hdd0:");
    else {
        if (strlen("pfs0:") + strlen(ctx->path) + 1 + strlen(argv[1]) >= sizeof(tmp)) {
            fprintf(stderr, "(!) Path too long.\n");
            return (-1);
        }
        strcpy(tmp, "pfs0:");
        strcat(tmp, ctx->path);
        if (tmp[strlen(tmp) - 1] != '/')
            strcat(tmp, "/");
    }
    strcat(tmp, argv[1]);
    int result = iomanX_rename(tmp, argv[2]);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_rmpart(context_t *ctx, int argc, char *argv[])
{
    char tmp[256];
    strcpy(tmp, "hdd0:");
    strcat(tmp, argv[1]);
    int result = iomanX_remove(tmp);
    if (result < 0)
        fprintf(stderr, "(!) %s: %s.\n", tmp, strerror(-result));
    return (result);
}

static int do_help(context_t *ctx, int argc, char *argv[])
{
    fputs(
        "~Command List~\n"
        "lcd [path] - print/change the local working directory\n"
        "device <device> - use this PS2 HDD;\n"
        "initialize - blank and create APA/PFS on a new PS2 HDD (destructive);\n"
        "mkpart <part_name> <size> <fstype> - create a new PFS formatted partition;\n"
        "\tSize must end with M or G literal (like 384M or 3G);\n"
        "\tAcceptable fs types: {PFS, CFS, HDL, REISER, EXT2, EXT2SWAP, MBR};\n"
        "\tOnly fs type PFS will format partition, other partitions should be formatted by another utilities;\n"
        "mount <part_name> - mount a partition;\n"
        "umount - un-mount a partition;\n"
        "ls [-l] - no mount: list partitions; mount: list files/dirs; -l: verbose list;\n"
        "rename <curr_name> <new_name> - no mount: rename partition; mount: rename a file/dir.\n"
        "mkdir <dir_name> - create a new directory;\n"
        "rmdir <dir_name> - delete an existing empty directory;\n"
        "pwd - print current PS2 HDD directory;\n"
        "cd <dir_name> - change directory;\n"
        "get <file_name> [local_path] - copy file from PS2 HDD; optional local absolute path (UTF-8);\n"
        "put <local_path> [pfs_name] - copy file to PS2 HDD; paths/names are UTF-8 on Windows;\n"
        "\toptional pfs_name is stored as UTF-8 bytes on PFS; absolute local path allowed;\n"
        "rm <file_name> - delete a file;\n"
        "rename <curr_name> <new_name> - rename a file/dir/partition.\n"
        "rmpart <part_name> - remove partition (destructive).\n"
        "df - no mount: display free space on the whole HDD; mount: display free space on partition.\n"
        "exit/quit/bye - exits the program. (Do this before you unplug your HDD)\n",
        stderr);
    return (0);
}

static int exec(void *data, int argc, char *argv[])
{
    if (argc == 0)
        return (0);

    struct command
    {
        const char *name;
        int args;
        enum requirements req;
        int (*process)(context_t *ctx, int argc, char *argv[]);
    };
    static const struct command CMD[] = {
        {"lcd", 0, no_req, &do_lcd},
        {"lcd", 1, no_req, &do_lcd},
        {"device", 1, need_no_device, &do_device},
        {"initialize", 0, need_device + need_no_mount, &do_initialize},
        {"initialize", 1, need_device + need_no_mount, &do_initialize},
        {"mkpart", 3, need_device, &do_mkpart},
        /* {"mkpfs", 1, need_device, &do_mkpfs}, */
        {"mount", 1, need_device + need_no_mount, &do_mount},
        {"umount", 0, need_device + need_mount, &do_umount},
        {"ls", 0, need_device, &do_ls},
        {"ls", 1, need_device, &do_ls},
        {"mkdir", 1, need_device + need_mount, &do_mkdir},
        {"rmdir", 1, need_device + need_mount, &do_rmdir},
        {"pwd", 0, need_device + need_mount, &do_pwd},
        {"apa_sync", 0, need_device + need_mount, &do_apa_sync},
        {"cd", 1, need_device + need_mount, &do_cd},
        {"get", 1, need_device + need_mount, &do_get},
        {"get", 2, need_device + need_mount, &do_get},
        {"put", 1, need_device + need_mount, &do_put},
        {"put", 2, need_device + need_mount, &do_put},
        {"rm", 1, need_device + need_mount, &do_rm},
        {"rmpart", 1, need_device, &do_rmpart},
        {"df", 0, need_device, &do_df},
        {"rename", 2, need_device, &do_rename},
        {"help", 0, no_req, &do_help},
    };
    static const size_t CMD_COUNT = sizeof(CMD) / sizeof(CMD[0]);

    context_t *ctx = (context_t *)data;
    unsigned int i;
    for (i = 0; i < CMD_COUNT; ++i) {
        const struct command *cmd = CMD + i;
        if (!strcmp(argv[0], cmd->name) && cmd->args == argc - 1) {
            if (check_requirements(ctx, cmd->req))
                return ((*cmd->process)(ctx, argc, argv));
            else
                return (0);
        }
    }

    fprintf(stderr, "(!) %s: unknown command or bad number of arguments.\n",
            argv[0]);
    return (0);
}


/* APA_EXPORT_STREAM_V1 */
static int apa_stream_line(FILE *in, char *value, size_t capacity)
{
    char *end;
    if (!fgets(value, (int)capacity, in) || !(end = strchr(value, '\n')))
        return -EINVAL;
    *end = '\0';
    if (!*value || strchr(value, '\r')) return -EINVAL;
    return 0;
}

static int apa_export_stream(FILE *in, FILE *out, FILE *err)
{
    extern void atad_close(void);
    char device[4096], partition[64], remote[1024], path[1030], mount[80];
    context_t ctx;
    iox_stat_t st;
    FILE *wire = NULL;
    unsigned char *buffer = NULL, length[8];
    uint64_t remaining, size;
    int fd = -1, result = -EIO, wire_fd, i;
    memset(&ctx, 0, sizeof(ctx));
    strcpy(ctx.path, "/");
    /* Preserve the actual pipe; ALL driver/banner printf output goes to stderr. */
#ifdef _WIN32
    wire_fd = _dup(_fileno(out));
    if (wire_fd < 0 || _dup2(_fileno(err), _fileno(stdout)) != 0) return 1;
    _setmode(wire_fd, _O_BINARY);
    _setmode(_fileno(in), _O_BINARY);
    wire = _fdopen(wire_fd, "wb");
#else
    wire_fd = dup(fileno(out));
    if (wire_fd < 0 || dup2(fileno(err), fileno(stdout)) < 0) return 1;
    wire = fdopen(wire_fd, "wb");
#endif
    if (!wire) { close(wire_fd); return 1; }
    setvbuf(wire, NULL, _IOFBF, 512 * 1024);
    if (apa_stream_line(in,device,sizeof(device)) < 0 ||
        apa_stream_line(in,partition,sizeof(partition)) < 0 ||
        apa_stream_line(in,remote,sizeof(remote)) < 0) { result = -EINVAL; goto done; }
    if (strlen(partition) > 32 || strpbrk(partition,"/\\:") || remote[0] != '/' ||
        strstr(remote,"/../") || strcmp(remote,"/..") == 0 ||
        (strlen(remote) >= 3 && strcmp(remote+strlen(remote)-3,"/..") == 0)) {
        result = -EINVAL; goto done;
    }
    {
        char *args[] = {"device",device,NULL};
        result = do_device(&ctx,2,args);
        if (result < 0) goto done;
    }
    snprintf(mount,sizeof(mount),"hdd0:%s",partition);
    result = iomanX_mount("pfs0:",mount,FIO_MT_RDONLY,NULL,0);
    if (result < 0) goto done;
    ctx.mount = 1;
    snprintf(path,sizeof(path),"pfs0:%s",remote);
    result = iomanX_getstat(path,&st);
    if (result < 0) goto done;
    if ((st.mode & FIO_S_IFMT) != FIO_S_IFREG) { result = -EINVAL; goto done; }
    size = ((uint64_t)st.hisize << 32) | (uint64_t)st.size;
    if (size > INT64_MAX) { result = -EINVAL; goto done; }
    fd = iomanX_open(path,FIO_O_RDONLY);
    if (fd < 0) { result = fd; goto done; }
    buffer = malloc(512 * 1024);
    if (!buffer) { result = -ENOMEM; goto done; }
    for (i=0;i<8;i++) length[i] = (unsigned char)(size >> (8*i));
    result = -EIO;
    if (fwrite("APASTR01",1,8,wire) != 8 || fwrite(length,1,8,wire) != 8) goto done;
    result = 0; remaining = size;
    while (remaining) {
        int want = remaining > 512*1024 ? 512*1024 : (int)remaining;
        int got = iomanX_read(fd,buffer,want);
        size_t sent = 0;
        if (got <= 0) { result = got < 0 ? got : -EIO; break; }
        while (sent < (size_t)got) {
            size_t n = fwrite(buffer+sent,1,(size_t)got-sent,wire);
            if (!n) { result = -EIO; break; }
            sent += n;
        }
        if (result < 0) break;
        remaining -= (uint64_t)got;
    }
done:
    free(buffer);
    if (fd >= 0 && iomanX_close(fd) < 0 && result >= 0) result = -EIO;
    if (ctx.mount && iomanX_umount("pfs0:") < 0 && result >= 0) result = -EIO;
    if (ctx.setup) atad_close();
    if (fflush(wire) != 0 && result >= 0) result = -EIO;
    if (fclose(wire) != 0 && result >= 0) result = -EIO;
    if (result < 0) fprintf(err,"APA_EXPORT_STREAM_V1 failed: %d\n",result);
    return result < 0 ? 1 : 0;
}

int shell(FILE *in, FILE *out, FILE *err)
{
    if (getenv("APA_EXPORT_STREAM_V1") && strcmp(getenv("APA_EXPORT_STREAM_V1"),"1") == 0)
        return apa_export_stream(in,out,err);
    extern void atad_close(void); /* fake_sdk/atad.c */
    context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    strcpy(ctx.path, "/");

    fputs(
        "pfsshell for POSIX systems\n"
        "https://github.com/ps2homebrew/pfsshell\n"
        "\n"
        "This program uses pfs, apa, iomanX, \n"
        "code from ps2sdk (https://github.com/ps2dev/ps2sdk)\n"
        "\n"
        "Type \"help\" for a list of commands.\n"
        "\n",
        stderr);

    int result = shell_loop(in, out, err, &exec, &ctx);
    if (ctx.mount)
        do_umount(&ctx, 0, NULL);
    atad_close();
    return (result);
}
