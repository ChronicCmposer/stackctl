/*
 * embed.c — build-time helper that turns a text file into a C string
 * definition. Invoked by the //core/logs:collector_py_c genrule; not shipped.
 *
 * Usage: embed <input-file>
 * Emits: const char logs_collector_py[] = "...";
 */

#include <stdio.h>

int main(int argc, char **argv) {
    FILE *file;
    int ch;

    if (argc != 2) {
        fprintf(stderr, "usage: embed <input-file>\n");
        return 2;
    }
    file = fopen(argv[1], "rb");
    if (file == NULL) {
        perror("embed: open");
        return 1;
    }
    fputs("const char logs_collector_py[] =\n\"", stdout);
    while ((ch = fgetc(file)) != EOF) {
        switch (ch) {
        case '\\':
            fputs("\\\\", stdout);
            break;
        case '"':
            fputs("\\\"", stdout);
            break;
        case '\n':
            fputs("\\n\"\n\"", stdout);
            break;
        case '\r':
            fputs("\\r", stdout);
            break;
        case '\t':
            fputs("\\t", stdout);
            break;
        default:
            if (ch >= 0x20 && ch <= 0x7e) {
                fputc(ch, stdout);
            } else {
                fprintf(stdout, "\\%03o", (unsigned)ch & 0xffu);
            }
            break;
        }
    }
    fputs("\";\n", stdout);
    fclose(file);
    return 0;
}
