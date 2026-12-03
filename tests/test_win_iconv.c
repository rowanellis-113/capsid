#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <iconv.h>

static int check(const char* encoding, const char* input, size_t length, size_t consumed,
                 const char* expected, size_t produced, int expected_errno) {
    iconv_t cd = iconv_open("UTF-8", encoding);
    const char* next = input;
    char output[16] = {0};
    char* out = output;
    size_t left = length, space = sizeof(output);
    if (cd == (iconv_t)-1)
        return 1;
    errno = 0;
    size_t result = iconv(cd, &next, &left, &out, &space);
    int saved = errno;
    int ok = (expected_errno ? result == (size_t)-1 && saved == expected_errno : result == 0) &&
             next == input + consumed && left == length - consumed && out == output + produced &&
             space == sizeof(output) - produced && memcmp(output, expected, produced) == 0;
    if (!ok)
        fprintf(stderr, "%s: errno=%d, consumed=%zu, produced=%zu\n", encoding, saved,
                length - left, sizeof(output) - space);
    return iconv_close(cd) != 0 || !ok;
}

int main(void) {
    return check("UTF-32LE", "\x41\0\0\0\x00\xf6\x01\0", 8, 8, "A\xf0\x9f\x98\x80", 5, 0) ||
           check("UTF-32LE", "\x41\0\0\0\0\0\0\x80", 8, 4, "A", 1, EILSEQ) ||
           check("UTF-32BE", "\0\0\0\x41\x80\0\0\0", 8, 4, "A", 1, EILSEQ) ||
           check("UTF-32LE", "\x41\0\0\0\x01\0", 6, 4, "A", 1, EINVAL) ||
           check("GB18030", "A\xd6\xd0", 3, 3, "A\xe4\xb8\xad", 4, 0) ||
           check("GB18030", "A\xff", 2, 1, "A", 1, EILSEQ) ||
           check("GB18030", "A\x81\x30", 3, 1, "A", 1, EINVAL);
}
