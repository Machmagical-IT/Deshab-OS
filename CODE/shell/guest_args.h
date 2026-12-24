/* Small argv parser: group quoted text, never expand or evaluate it. */
static int split_args(const char *p, char argv[16][64], int cap) {
    int count = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (count == cap) return -1;
        char quote = 0;
        int n = 0;
        while (*p && (quote || (*p != ' ' && *p != '\t'))) {
            char c = *p++;
            if (!quote && (c == '\'' || c == '"')) { quote = c; continue; }
            if (quote && c == quote) { quote = 0; continue; }
            if (n == 63) return -1;
            argv[count][n++] = c;
        }
        if (quote) return -1;
        argv[count++][n] = 0;
    }
    return count;
}
