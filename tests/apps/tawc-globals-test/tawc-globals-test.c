/*
 * Dump the globals a Wayland compositor advertises, and optionally assert that
 * some are present at a minimum version.
 *
 * Exists because tawc advertises a fair number of globals purely because some
 * client refuses to start without them (see commit f28a8b4), and a version
 * regression in one of those is invisible until that client silently exits.
 * zwp_linux_dmabuf_v1 is the sharp case: both Xwayland's GLAMOR and KWin's
 * nested backend check for version 4 specifically, and smithay's plain
 * `create_global` produces a version 3 global that looks fine in a registry
 * listing.
 *
 * Usage:
 *   tawc-globals-test                      list every global, exit 0
 *   tawc-globals-test iface:minver ...     also require each; exit 1 if any is
 *                                          missing or older than minver
 *
 * Exit codes:
 *   0  connected, listed, and every requirement met
 *   1  a requirement was not met (the report says which)
 *   2  could not connect to the compositor
 *   3  bad usage
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wayland-client.h>

#define MAX_GLOBALS 256
#define MAX_REQS 32

struct global {
	char interface[128];
	uint32_t version;
};

struct req {
	const char *interface;
	uint32_t min_version;
	int met;
	uint32_t found_version; /* 0 = not seen at all */
};

struct state {
	struct global globals[MAX_GLOBALS];
	int n_globals;
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
	(void)registry;
	(void)name;
	struct state *st = data;
	if (st->n_globals >= MAX_GLOBALS)
		return;
	struct global *g = &st->globals[st->n_globals++];
	snprintf(g->interface, sizeof g->interface, "%s", interface);
	g->version = version;
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static int compare_globals(const void *a, const void *b)
{
	return strcmp(((const struct global *)a)->interface,
	              ((const struct global *)b)->interface);
}

int main(int argc, char **argv)
{
	struct req reqs[MAX_REQS];
	int n_reqs = 0;

	for (int i = 1; i < argc; i++) {
		if (n_reqs >= MAX_REQS) {
			fprintf(stderr, "too many requirements (max %d)\n", MAX_REQS);
			return 3;
		}
		char *colon = strrchr(argv[i], ':');
		if (!colon || colon == argv[i] || colon[1] == '\0') {
			fprintf(stderr, "bad requirement '%s', want <interface>:<minversion>\n", argv[i]);
			return 3;
		}
		*colon = '\0';
		reqs[n_reqs].interface = argv[i];
		reqs[n_reqs].min_version = (uint32_t)strtoul(colon + 1, NULL, 10);
		reqs[n_reqs].met = 0;
		reqs[n_reqs].found_version = 0;
		n_reqs++;
	}

	struct wl_display *display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "wl_display_connect failed (WAYLAND_DISPLAY=%s)\n",
		        getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "<unset>");
		return 2;
	}

	struct state st = { .n_globals = 0 };
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, &st);
	/* Two roundtrips: the first delivers the registry's globals, the second
	 * flushes anything a compositor sends in response to the bind-less
	 * listing. One is enough in practice; two costs nothing and removes a
	 * class of flake. */
	wl_display_roundtrip(display);
	wl_display_roundtrip(display);

	qsort(st.globals, (size_t)st.n_globals, sizeof st.globals[0], compare_globals);

	printf("globals: %d\n", st.n_globals);
	for (int i = 0; i < st.n_globals; i++) {
		printf("  %-48s v%u\n", st.globals[i].interface, st.globals[i].version);
		for (int r = 0; r < n_reqs; r++) {
			if (strcmp(reqs[r].interface, st.globals[i].interface) != 0)
				continue;
			/* Keep the highest version if a compositor ever advertises
			 * the same interface twice. */
			if (st.globals[i].version > reqs[r].found_version)
				reqs[r].found_version = st.globals[i].version;
			if (st.globals[i].version >= reqs[r].min_version)
				reqs[r].met = 1;
		}
	}

	int failed = 0;
	for (int r = 0; r < n_reqs; r++) {
		if (reqs[r].met) {
			printf("OK       %s >= v%u (have v%u)\n", reqs[r].interface,
			       reqs[r].min_version, reqs[r].found_version);
		} else if (reqs[r].found_version == 0) {
			printf("MISSING  %s (wanted >= v%u)\n", reqs[r].interface,
			       reqs[r].min_version);
			failed = 1;
		} else {
			printf("TOO OLD  %s v%u (wanted >= v%u)\n", reqs[r].interface,
			       reqs[r].found_version, reqs[r].min_version);
			failed = 1;
		}
	}

	wl_registry_destroy(registry);
	wl_display_disconnect(display);
	return failed;
}
