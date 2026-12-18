/*
 * build_info_writer.c — convert Bazel's stable-status.txt into the deployment
 * provenance manifest (BUILD-INFO.txt).
 *
 * The manifest is a two-line KEY=VALUE file containing the stamped release
 * identity (GIT_TAG, GIT_COMMIT). Missing or empty keys fall back to
 * "unknown", matching the default (unstamped) Bazel workspace status.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BUILD_INFO_TAG_KEY "STABLE_GIT_TAG"
#define BUILD_INFO_COMMIT_KEY "STABLE_GIT_COMMIT"
#define BUILD_INFO_UNKNOWN "unknown"

typedef struct build_info_status {
    char *tag;
    char *commit;
} build_info_status;

static void status_free(build_info_status *status) {
    if (status == NULL) {
        return;
    }
    free(status->tag);
    free(status->commit);
    status->tag = NULL;
    status->commit = NULL;
}

static int replace_value(char **slot, const char *value) {
    size_t length = strlen(value);
    char *copy = malloc(length + 1);

    if (copy == NULL) {
        return ENOMEM;
    }
    memcpy(copy, value, length + 1);
    free(*slot);
    *slot = copy;
    return 0;
}

static int parse_status_file(const char *path, build_info_status *status) {
    FILE *file;
    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    int rc = 0;

    file = fopen(path, "r");
    if (file == NULL) {
        return errno != 0 ? errno : EIO;
    }
    while ((length = getline(&line, &capacity, file)) >= 0) {
        size_t line_length = (size_t)length;
        char *space;

        while (line_length > 0 &&
               (line[line_length - 1] == '\n' ||
                line[line_length - 1] == '\r')) {
            line[--line_length] = '\0';
        }
        if (line_length == 0) {
            continue;
        }
        space = strchr(line, ' ');
        if (space == NULL) {
            continue;
        }
        *space = '\0';
        if (strcmp(line, BUILD_INFO_TAG_KEY) == 0) {
            rc = replace_value(&status->tag, space + 1);
        } else if (strcmp(line, BUILD_INFO_COMMIT_KEY) == 0) {
            rc = replace_value(&status->commit, space + 1);
        }
        if (rc != 0) {
            break;
        }
    }
    if (rc == 0 && ferror(file)) {
        rc = errno != 0 ? errno : EIO;
    }
    free(line);
    if (fclose(file) != 0 && rc == 0) {
        rc = errno != 0 ? errno : EIO;
    }
    return rc;
}

static int write_manifest(const char *path, const char *tag,
                          const char *commit) {
    int fd;
    FILE *file;
    int rc = 0;

    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return errno != 0 ? errno : EIO;
    }
    file = fdopen(fd, "w");
    if (file == NULL) {
        rc = errno != 0 ? errno : EIO;
        close(fd);
        return rc;
    }
    if (fprintf(file, "GIT_TAG=%s\nGIT_COMMIT=%s\n", tag, commit) < 0) {
        rc = EIO;
    }
    if (fclose(file) != 0 && rc == 0) {
        rc = errno != 0 ? errno : EIO;
    }
    return rc;
}

static const char *non_empty_or(const char *value, const char *fallback) {
    if (value == NULL || value[0] == '\0') {
        return fallback;
    }
    return value;
}

static int run(int argc, char **argv) {
    build_info_status status = {0};
    const char *tag;
    const char *commit;
    int rc;

    if (argc != 3) {
        fprintf(stderr,
                "build_info_writer: usage: "
                "build_info_writer <stable-status.txt> <output>\n");
        return 1;
    }
    rc = parse_status_file(argv[1], &status);
    if (rc != 0) {
        fprintf(stderr, "build_info_writer: open %s: %s\n", argv[1],
                strerror(rc));
        status_free(&status);
        return 1;
    }
    tag = non_empty_or(status.tag, BUILD_INFO_UNKNOWN);
    commit = non_empty_or(status.commit, BUILD_INFO_UNKNOWN);
    rc = write_manifest(argv[2], tag, commit);
    if (rc != 0) {
        fprintf(stderr, "build_info_writer: write %s: %s\n", argv[2],
                strerror(rc));
        status_free(&status);
        return 1;
    }
    status_free(&status);
    return 0;
}

int main(int argc, char **argv) { return run(argc, argv); }
