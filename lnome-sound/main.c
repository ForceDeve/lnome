// lnome-sound: the speakers' volume and the microphone's, over one connection to PipeWire.
// lnome-shell keeps one running; the volume keys call it with a command, which the running one does
// (or, without a shell, this one).
//
//   lnome-sound                         watches, for lnome-shell:
//     out:  sink <percent> <muted>      the default output, whenever something about it changes
//           source <percent> <muted>    the default microphone
//           output <port>\t<port's description>\t<device>
//     in:   the commands below, one a line; it ends when its input does
//   lnome-sound volume 0.1+ | 0.1- | 0.45      (never above 1, that's 100 %)
//   lnome-sound mute toggle | 1 | 0            the output
//   lnome-sound mic toggle | 1 | 0             the microphone
//
// Sound cards have their volume on the device (its "route": speakers, headphones…), where
// WirePlumber also keeps it for the next time. What has no device has it on its node.
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pipewire/pipewire.h>
// After it: needs struct spa_hook.
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/raw.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/result.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
	uint32_t n;
	float at[SPA_AUDIO_MAX_CHANNELS];
	bool muted;
} Volume;

// Every sink and source there is, in case it becomes the default one.
typedef struct Node Node;
struct Node {
	Node *next;
	uint32_t id, device;
	bool is_sink;
	char *name, *description;
};

// The default one of its kind: the only one listened to.
typedef struct {
	const char *key; // in PipeWire's "default" metadata
	char name[256];
	uint32_t node_id, device_id;
	struct pw_proxy *node, *device;
	struct spa_hook on_node, on_device;
	int card_device; // which of the device's routes is this node's; -1: not known
	Volume on_itself, routed;
	bool has_route;
	uint32_t route;
	char port[128], port_text[128];
	char said[16 + 3 * 256];
	char said_output[3 * 256];
} Default;

static struct pw_main_loop *loop;
static struct pw_core *core;
static struct pw_registry *registry;
static struct pw_proxy *metadata;
static struct spa_hook on_core, on_registry, on_metadata;
static Node *nodes;
static Default sink = {.key = "default.audio.sink", .node_id = SPA_ID_INVALID, .card_device = -1};
static Default source = {.key = "default.audio.source", .node_id = SPA_ID_INVALID, .card_device = -1};
static int waiting;         // for the answer to this
static int rounds = 5;      // and this many times over
static const char *command; // the only thing to do; NULL: watch
static int status;

// ---- what there is --------------------------------------------------------------------------

static const Volume *volume_of(const Default *d) {
	return d->has_route ? &d->routed : &d->on_itself;
}

static float loudest(const Volume *v) {
	float max = 0;
	for (uint32_t i = 0; i < v->n; i++)
		max = fmaxf(max, v->at[i]);
	return max;
}

static Node *node_of(uint32_t id) {
	for (Node *n = nodes; n; n = n->next)
		if (n->id == id)
			return n;
	return NULL;
}

static void say(Default *d) {
	if (command || waiting) // all of it is known once the answer's there
		return;
	const Volume *v = volume_of(d);
	if (!d->node || !v->n)
		return;
	char line[sizeof(d->said)];
	snprintf(line, sizeof(line), "%s %ld %d\n", d == &sink ? "sink" : "source", lroundf(cbrtf(loudest(v)) * 100), v->muted);
	if (strcmp(line, d->said))
		fputs(strcpy(d->said, line), stdout);
	const Node *n = node_of(d->node_id);
	if (d == &sink && n) {
		snprintf(line, sizeof(d->said_output), "output %s\t%s\t%s\n", d->has_route ? d->port : "",
			d->has_route ? d->port_text : "", n->description);
		if (strcmp(line, d->said_output))
			fputs(strcpy(d->said_output, line), stdout);
	}
	fflush(stdout);
}

static void read_props(const struct spa_pod *props, Volume *v) {
	const struct spa_pod_prop *p;
	SPA_POD_OBJECT_FOREACH((const struct spa_pod_object *)props, p) {
		if (p->key == SPA_PROP_mute)
			spa_pod_get_bool(&p->value, &v->muted);
		else if (p->key == SPA_PROP_channelVolumes)
			v->n = spa_pod_copy_array(&p->value, SPA_TYPE_Float, v->at, SPA_AUDIO_MAX_CHANNELS);
	}
}

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param) {
	Default *d = data;
	if (id != SPA_PARAM_Props || !param || !spa_pod_is_object(param))
		return;
	read_props(param, &d->on_itself);
	say(d);
}

static void on_node_info(void *data, const struct pw_node_info *info) {
	Default *d = data;
	// Asking beats subscribing: a sound card says that its volume changed, but not to what.
	if (info->change_mask & PW_NODE_CHANGE_MASK_PARAMS)
		pw_node_enum_params((struct pw_node *)d->node, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
	const char *v = info->props ? spa_dict_lookup(info->props, "card.profile.device") : NULL;
	int now = v ? atoi(v) : -1;
	if (now == d->card_device || !(info->change_mask & PW_NODE_CHANGE_MASK_PROPS))
		return;
	d->card_device = now;
	d->has_route = false;
	if (d->device) // its routes may have come first
		pw_device_enum_params((struct pw_device *)d->device, 0, SPA_PARAM_Route, 0, UINT32_MAX, NULL);
}

static void on_device_info(void *data, const struct pw_device_info *info) {
	Default *d = data;
	if (info->change_mask & PW_DEVICE_CHANGE_MASK_PARAMS)
		pw_device_enum_params((struct pw_device *)d->device, 0, SPA_PARAM_Route, 0, UINT32_MAX, NULL);
}

static void on_device_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param) {
	Default *d = data;
	int route = -1, device = -1;
	const char *name = "", *text = "";
	struct spa_pod *props = NULL;
	if (id != SPA_PARAM_Route || !param || spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamRoute, NULL,
			SPA_PARAM_ROUTE_index, SPA_POD_Int(&route),
			SPA_PARAM_ROUTE_device, SPA_POD_Int(&device),
			SPA_PARAM_ROUTE_name, SPA_POD_OPT_String(&name),
			SPA_PARAM_ROUTE_description, SPA_POD_OPT_String(&text),
			SPA_PARAM_ROUTE_props, SPA_POD_OPT_Pod(&props)) < 0)
		return;
	if (device != d->card_device || !props || !spa_pod_is_object(props))
		return;
	Volume v = {0};
	read_props(props, &v);
	if (!v.n)
		return; // a digital output: it's on the node
	d->routed = v;
	d->has_route = true;
	d->route = route;
	snprintf(d->port, sizeof(d->port), "%s", name);
	snprintf(d->port_text, sizeof(d->port_text), "%s", text);
	say(d);
}

static const struct pw_node_events node_events = {PW_VERSION_NODE_EVENTS, .info = on_node_info, .param = on_node_param};
static const struct pw_device_events device_events = {PW_VERSION_DEVICE_EVENTS, .info = on_device_info, .param = on_device_param};

static void let_go(Default *d) {
	if (d->node) {
		spa_hook_remove(&d->on_node);
		pw_proxy_destroy(d->node);
	}
	if (d->device) {
		spa_hook_remove(&d->on_device);
		pw_proxy_destroy(d->device);
	}
	d->node = d->device = NULL;
	d->node_id = SPA_ID_INVALID;
	d->card_device = -1;
	d->has_route = false;
	d->on_itself = d->routed = (Volume){0};
}

// Listens to the node that's the default one now.
static void follow(Default *d) {
	Node *n = nodes;
	while (n && (n->is_sink != (d == &sink) || strcmp(n->name, d->name)))
		n = n->next;
	if (d->node && n && n->id == d->node_id)
		return;
	let_go(d);
	if (!n)
		return;
	d->node = pw_registry_bind(registry, n->id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
	if (!d->node)
		return;
	d->node_id = n->id;
	d->device_id = n->device;
	pw_node_add_listener((struct pw_node *)d->node, &d->on_node, &node_events, d);
	if (n->device != SPA_ID_INVALID)
		d->device = pw_registry_bind(registry, n->device, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0);
	if (d->device)
		pw_device_add_listener((struct pw_device *)d->device, &d->on_device, &device_events, d);
	// Volume, route and name come one by one: speak when they're all there.
	rounds = rounds > 3 ? rounds : 3;
	waiting = pw_core_sync(core, PW_ID_CORE, 0);
}

static int on_property(void *data, uint32_t subject, const char *key, const char *type, const char *value) {
	if (subject != PW_ID_CORE || !key)
		return 0;
	for (int i = 0; i < 2; i++) {
		Default *d = i ? &source : &sink;
		if (strcmp(key, d->key))
			continue;
		// {"name":"alsa_output…"}; names have nothing in them that JSON would escape.
		char name[256] = "";
		const char *at = value ? strstr(value, "\"name\"") : NULL;
		if (at)
			sscanf(at + 6, " : \"%255[^\"]", name);
		strcpy(d->name, name);
		follow(d);
	}
	return 0;
}

static const struct pw_metadata_events metadata_events = {PW_VERSION_METADATA_EVENTS, .property = on_property};

static void on_global(void *data, uint32_t id, uint32_t permissions, const char *type, uint32_t version,
	const struct spa_dict *props) {
	if (!props)
		return;
	const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
	if (!metadata && !strcmp(type, PW_TYPE_INTERFACE_Metadata) && name && !strcmp(name, "default")) {
		metadata = pw_registry_bind(registry, id, type, PW_VERSION_METADATA, 0);
		if (metadata)
			pw_metadata_add_listener((struct pw_metadata *)metadata, &on_metadata, &metadata_events, NULL);
		return;
	}
	const char *class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
	name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
	if (strcmp(type, PW_TYPE_INTERFACE_Node) || !class || !name)
		return;
	bool is_sink = !strcmp(class, "Audio/Sink") || !strcmp(class, "Audio/Duplex");
	if (!is_sink && strncmp(class, "Audio/Source", 12)) // and Audio/Source/Virtual
		return;
	const char *device = spa_dict_lookup(props, PW_KEY_DEVICE_ID);
	const char *text = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
	Node *n = calloc(1, sizeof(Node));
	*n = (Node){nodes, id, device ? (uint32_t)atoi(device) : SPA_ID_INVALID, is_sink, strdup(name), strdup(text ? text : name)};
	nodes = n;
	follow(is_sink ? &sink : &source);
}

static void on_global_gone(void *data, uint32_t id) {
	for (Node **n = &nodes; *n; n = &(*n)->next)
		if ((*n)->id == id) {
			Node *gone = *n;
			*n = gone->next;
			free(gone->name);
			free(gone->description);
			free(gone);
			break;
		}
	for (int i = 0; i < 2; i++) {
		Default *d = i ? &source : &sink;
		if (d->node_id == id)
			let_go(d);
	}
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS, .global = on_global, .global_remove = on_global_gone};

// ---- changing it ----------------------------------------------------------------------------

static void set(Default *d, const Volume *v) {
	uint8_t space[4096];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(space, sizeof(space));
	struct spa_pod_frame route, props;
	if (d->has_route) {
		spa_pod_builder_push_object(&b, &route, SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
		spa_pod_builder_add(&b, SPA_PARAM_ROUTE_index, SPA_POD_Int(d->route), SPA_PARAM_ROUTE_device,
			SPA_POD_Int(d->card_device), SPA_PARAM_ROUTE_save, SPA_POD_Bool(true), 0);
		spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
	}
	spa_pod_builder_push_object(&b, &props, SPA_TYPE_OBJECT_Props, d->has_route ? SPA_PARAM_Route : SPA_PARAM_Props);
	spa_pod_builder_add(&b, SPA_PROP_mute, SPA_POD_Bool(v->muted), SPA_PROP_channelVolumes,
		SPA_POD_Array(sizeof(float), SPA_TYPE_Float, v->n, v->at), 0);
	struct spa_pod *pod = spa_pod_builder_pop(&b, &props);
	if (d->has_route) {
		pod = spa_pod_builder_pop(&b, &route);
		pw_device_set_param((struct pw_device *)d->device, SPA_PARAM_Route, 0, pod);
		d->routed = *v; // the next step counts from here, even if it comes before the answer
	} else {
		pw_node_set_param((struct pw_node *)d->node, SPA_PARAM_Props, 0, pod);
		d->on_itself = *v;
	}
}

static bool do_command(const char *line) {
	char what[16], how[32];
	if (sscanf(line, "%15s %31s", what, how) != 2)
		return false;
	Default *d = strcmp(what, "mic") ? &sink : &source;
	bool is_volume = !strcmp(what, "volume");
	if (!is_volume && strcmp(what, "mute") && strcmp(what, "mic"))
		return false;
	Volume v = *volume_of(d);
	if (!d->node || !v.n)
		return false;
	if (is_volume) {
		char *end;
		float by = strtof(how, &end), old = loudest(&v), was = cbrtf(old);
		if (end == how || !isfinite(by))
			return false;
		float to = *end == '+' ? fmaxf(was, fminf(was + by, 1)) : *end == '-' ? was - by : by;
		if (*end == '+' && was > 1)
			to = 1;
		to = fminf(fmaxf(to, 0), 1);
		for (uint32_t i = 0; i < v.n; i++) // the balance between them stays
			v.at[i] = old > 0 ? v.at[i] / old * to * to * to : to * to * to;
	} else {
		v.muted = !strcmp(how, "toggle") ? !v.muted : atoi(how);
	}
	set(d, &v);
	say(d);
	return true;
}

static void on_input(void *data, int fd, uint32_t mask) {
	static char text[512];
	static size_t have;
	if (mask & SPA_IO_IN) {
		ssize_t got = read(fd, text + have, sizeof(text) - 1 - have);
		if (got > 0) {
			have += got;
			text[have] = 0;
			char *line = text;
			for (char *end; (end = strchr(line, '\n')); line = end + 1) {
				*end = 0;
				do_command(line);
			}
			have = strlen(line);
			memmove(text, line, have + 1);
			if (have == sizeof(text) - 1)
				have = 0;
			return;
		}
		if (got < 0 && (errno == EAGAIN || errno == EINTR))
			return;
	}
	pw_main_loop_quit(loop);
}

// ---- one command, from the volume keys ------------------------------------------------------

static bool address(struct sockaddr_un *a) {
	const char *dir = getenv("XDG_RUNTIME_DIR");
	*a = (struct sockaddr_un){.sun_family = AF_UNIX};
	return dir && snprintf(a->sun_path, sizeof(a->sun_path), "%s/lnome-sound", dir) < (int)sizeof(a->sun_path);
}

static bool hand_over(const char *what) {
	struct sockaddr_un a;
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	bool ok = address(&a) && connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && send(fd, what, strlen(what), 0) > 0;
	close(fd);
	return ok;
}

static void on_message(void *data, int fd, uint32_t mask) {
	char text[64];
	ssize_t got = recv(fd, text, sizeof(text) - 1, MSG_DONTWAIT);
	if (got <= 0)
		return;
	text[got] = 0;
	do_command(text);
}

static void on_done(void *data, uint32_t id, int seq) {
	if (id != PW_ID_CORE || seq != waiting)
		return;
	// What's there now has asked for more: the metadata, then the nodes, then their values.
	if (--rounds > 0) {
		waiting = pw_core_sync(core, PW_ID_CORE, 0);
		return;
	}
	waiting = 0;
	if (!command) {
		say(&sink);
		say(&source);
		return;
	}
	static bool did;
	if (!did) {
		did = true;
		status = do_command(command) ? 0 : 1;
		waiting = pw_core_sync(core, PW_ID_CORE, 0); // until it has arrived
		return;
	}
	pw_main_loop_quit(loop);
}

static void on_error(void *data, uint32_t id, int seq, int res, const char *message) {
	if (id != PW_ID_CORE) // a node that went away meanwhile
		return;
	fprintf(stderr, "lnome-sound: %s\n", message);
	status = 1;
	pw_main_loop_quit(loop);
}

static const struct pw_core_events core_events = {PW_VERSION_CORE_EVENTS, .done = on_done, .error = on_error};

int main(int argc, char **argv) {
	static char line[64];
	if (argc == 3) {
		snprintf(line, sizeof(line), "%s %s", argv[1], argv[2]);
		if (hand_over(line))
			return 0;
		command = line;
	} else if (argc != 1) {
		fputs("lnome-sound [volume 0.1+|0.1-|0.5] [mute toggle|0|1] [mic toggle|0|1]\n", stderr);
		return 2;
	}

	pw_init(NULL, NULL);
	loop = pw_main_loop_new(NULL);
	struct pw_loop *l = pw_main_loop_get_loop(loop);
	struct pw_context *context = pw_context_new(l, NULL, 0);
	core = context ? pw_context_connect(context, NULL, 0) : NULL;
	if (!core) {
		fprintf(stderr, "lnome-sound: no PipeWire: %s\n", strerror(errno));
		return 1;
	}
	pw_core_add_listener(core, &on_core, &core_events, NULL);
	registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(registry, &on_registry, &registry_events, NULL);
	waiting = pw_core_sync(core, PW_ID_CORE, 0);

	struct sockaddr_un a;
	if (!command) {
		fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
		pw_loop_add_io(l, 0, SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR, false, on_input, NULL);
		int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (address(&a)) {
			unlink(a.sun_path); // an earlier one's
			if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
				pw_loop_add_io(l, fd, SPA_IO_IN, true, on_message, NULL);
		}
	}
	pw_main_loop_run(loop);
	return status;
}
