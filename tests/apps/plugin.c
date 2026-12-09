int plugin_sample(int x);
int plugin_sample(int x) {
    static int bias = 11;
    return 3 * x + bias++;
}
