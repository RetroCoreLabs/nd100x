/*
 * test_open_image_hf.c - a program image is opened through ndmonlib's host file calls when the host
 * gives its own file entry (sintranx BUGS S113: a program on an entered disc image is served only
 * through mon_hf_open / mon_hf_pread, and ndlib_open_image opened it with a plain host open, so
 * "Cannot open the program file: No such file or directory"). Built only with ndmonlib.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ndlib_types.h"
#include "ndlib_protos.h"

#include <ndmon/mon_host_files.h>
#include <ndmon/mon_host_services.h>

static int s_fails = 0;
static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        s_fails++;
    }
}

/* One file, held by the "host" only: no host folder has it. */
static const char k_path[] = "/no-such-host-folder/DISC/USER/PROG.PROG";
static unsigned char s_bytes[3000];
static int s_open_count = 0;
static int s_closed = 0;
static int s_handle;

static int hf_open(void *ctx, const char *path, const char *mode, MonHostFile **out)
{
    (void)ctx;
    s_open_count++;
    if (strcmp(path, k_path) != 0 || strcmp(mode, "rb") != 0)
    {
        return -1;
    }
    *out = (MonHostFile *)&s_handle;
    return 0;
}
static long hf_pread(void *ctx, MonHostFile *f, uint64_t pos, void *buf, size_t n)
{
    (void)ctx;
    (void)f;
    if (pos >= sizeof s_bytes)
    {
        return 0;
    }
    if (n > sizeof s_bytes - pos)
    {
        n = (size_t)(sizeof s_bytes - pos);
    }
    if (n > 700u)
    {
        n = 700u; /* a host may give fewer bytes than asked */
    }
    memcpy(buf, s_bytes + pos, n);
    return (long)n;
}
static int hf_size(void *ctx, MonHostFile *f, uint64_t *out)
{
    (void)ctx;
    (void)f;
    *out = sizeof s_bytes;
    return 0;
}
static int hf_close(void *ctx, MonHostFile *f)
{
    (void)ctx;
    (void)f;
    s_closed++;
    return 0;
}

int main(void)
{
    for (size_t i = 0; i < sizeof s_bytes; i++)
    {
        s_bytes[i] = (unsigned char)(i * 7u + 3u); /* bit 7 set in many: read as they are */
    }
    MonDirectoryHost host;
    memset(&host, 0, sizeof host);
    host.open = hf_open;
    host.pread = hf_pread;
    host.size = hf_size;
    host.close = hf_close;
    MonHostServices services;
    memset(&services, 0, sizeof services);
    services.directories = &host;
    mon_host_services_set(&services);

    const char *why = NULL;
    FILE *f = ndlib_open_image(k_path, &why);
    check(f != NULL, "a program only the host's file entry has is opened");
    check(s_open_count == 1, "through the host's open");
    if (f)
    {
        unsigned char got[sizeof s_bytes + 1];
        const size_t n = fread(got, 1, sizeof got, f);
        check(n == sizeof s_bytes && memcmp(got, s_bytes, sizeof s_bytes) == 0,
              "every byte as the host gave it, and then the end of the file");
        check(fseek(f, 100, SEEK_SET) == 0 && fgetc(f) == s_bytes[100], "and it can be read again from a place");
        fclose(f);
    }
    check(s_closed == 1, "the host's file is closed");

    why = NULL;
    f = ndlib_open_image("/no-such-host-folder/DISC/USER/OTHER.PROG", &why);
    check(f == NULL && why != NULL && why[0] != '\0', "a name the host does not have: not opened, with a reason");
    if (f)
    {
        fclose(f);
    }
    mon_host_services_set(NULL);
    printf("open_image_hf: %d failed\n", s_fails);
    return s_fails == 0 ? 0 : 1;
}
