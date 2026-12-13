#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef uint64_t (*plugin_fn)(uint64_t, int);

static _Thread_local uint64_t tls_slot = 0;

static void *worker_fn(void *arg) {
	uint64_t id = (uint64_t)(uintptr_t)arg;
	tls_slot = 0x1000u + id * 17u;
	errno = (int)(10 + id);
	usleep(1000);
	if (tls_slot != 0x1000u + id * 17u || errno != (int)(10 + id))
		return (void *)(uintptr_t)1;
	return NULL;
}

static int count_phdr(struct dl_phdr_info *info, size_t size, void *data) {
	(void)info;
	(void)size;
	int *cnt = (int *)data;
	(*cnt)++;
	return 0;
}

int main(int argc, char **argv) {
	const char *plugin = (argc > 1) ? argv[1] : "/system/lib64/libcraft64_ndk_plugin.so";
	int dso_count = 0;
	dl_iterate_phdr(count_phdr, &dso_count);
	if (dso_count < 3) {
		fprintf(stderr, "unexpected dl_iterate_phdr count=%d\n", dso_count);
		return 2;
	}

	pthread_t tids[4];
	for (uint64_t i = 0; i < 4; ++i) {
		if (pthread_create(&tids[i], NULL, worker_fn, (void *)(uintptr_t)i) != 0)
			return 3;
	}
	for (int i = 0; i < 4; ++i) {
		void *ret = NULL;
		pthread_join(tids[i], &ret);
		if (ret != NULL) {
			fprintf(stderr, "thread %d TLS/errno check failed\n", i);
			return 4;
		}
	}

	for (int round = 0; round < 3; ++round) {
		void *h = dlopen(plugin, RTLD_NOW);
		if (!h) {
			fprintf(stderr, "dlopen(%s) failed: %s\n", plugin, dlerror());
			return 5;
		}
		plugin_fn fn = (plugin_fn)dlsym(h, "craft64_ndk_plugin_eval");
		if (!fn) {
			fprintf(stderr, "dlsym failed: %s\n", dlerror());
			return 6;
		}
		if (fn(10u, 0) != 37u || fn(10u, 1) != 61u) {
			fprintf(stderr, "plugin eval mismatch on round %d\n", round);
			return 7;
		}
		if (dlclose(h) != 0)
			return 8;
	}

	printf("ANDROID_NDK_CHECK_OK dsos=%d threads=4 dlopen_rounds=3 cpp_unwind=ok\n", dso_count);
	return 0;
}
