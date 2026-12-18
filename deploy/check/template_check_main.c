#include "template_check.h"

#include <stdio.h>
#include <string.h>

static int parse_mode(const char *text, tc_mode *mode) {
    if (strcmp(text, "operator") == 0) {
        *mode = TC_MODE_OPERATOR;
        return 1;
    }
    if (strcmp(text, "infra") == 0) {
        *mode = TC_MODE_INFRA;
        return 1;
    }
    if (strcmp(text, "site-operator") == 0) {
        *mode = TC_MODE_SITE_OPERATOR;
        return 1;
    }
    if (strcmp(text, "site-infra") == 0) {
        *mode = TC_MODE_SITE_INFRA;
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
                "usage: template_check <operator|infra|site-operator|site-infra> FILE...\n");
        return 2;
    }
    tc_mode mode = TC_MODE_OPERATOR;
    if (!parse_mode(argv[1], &mode)) {
        fprintf(stderr, "template_check: unknown mode %s\n", argv[1]);
        return 2;
    }
    int status = 0;
    for (int i = 2; i < argc; i++) {
        int result = tc_check_file(argv[i], mode);
        if (result != 0) {
            status = result;
        }
    }
    return status;
}
