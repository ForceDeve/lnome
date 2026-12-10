// lnome-settings: the Sound page, over PipeWire's PulseAudio server: `pactl -f json list` says what
// there is, `pactl subscribe` when to look again. While the page is open `parec` also listens to the
// microphone for the level bar; closed, nothing runs.
#include "ui.h"

#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

#define METER "lnome-settings-level" // our own recording's client name
#define SAMPLES "/usr/share/sounds/alsa/"

// A volume: a slider and a mute button that go with it.
typedef struct {
	const char *kind; // pactl's: "sink", "source", "sink-input" or "source-output"
	char *target;     // its name or number
	GtkWidget *scale, *mute;
	GtkWidget *balance; // sinks only, or NULL
	gboolean muted, stereo;
	guint send_id;
	gint64 hold; // until then what pactl says is older than what the user did
} Vol;

// A program's sound.
typedef struct {
	char *key;
	gboolean seen;
	LiveRow r;
	Vol v;
	GtkWidget *where;
} App;

static struct {
	GtkWidget *note;
	GtkWidget *out_list, *out_vol_list, *in_heading, *in_list, *in_vol_list;
	GtkWidget *balance_row, *test_row;
	GtkWidget *app_heading, *app_list, *rec_heading, *rec_list, *card_heading, *card_list;
	GtkWidget *level;
	Vol out, in;
	char *out_sig, *in_sig, *card_sig; // what the lists show, to only rebuild them when it changes
	GHashTable *apps;                  // key -> App
	JsonNode *state;                   // the last `pactl list`
	char *def_sink, *def_source;
	gboolean open, filling, loud;
	GSubprocess *watch, *meter;
	GCancellable *cancel;
	guint refresh_id;
	gboolean reading, again;
	guint8 buf[1600]; // 100 ms of the microphone
	double shown_level;
} s;

static void refresh_soon(void);

// ---- JSON -----------------------------------------------------------------------------------

static const char *str(JsonObject *o, const char *name) {
	JsonNode *n = o ? json_object_get_member(o, name) : NULL;
	return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL;
}

static gboolean boolean(JsonObject *o, const char *name) {
	JsonNode *n = json_object_get_member(o, name);
	return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_BOOLEAN && json_node_get_boolean(n);
}

static gint64 integer(JsonObject *o, const char *name) {
	JsonNode *n = json_object_get_member(o, name);
	return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_INT64 ? json_node_get_int(n) : -1;
}

static JsonObject *object(JsonObject *o, const char *name) {
	JsonNode *n = o ? json_object_get_member(o, name) : NULL;
	return n && JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : NULL;
}

static JsonArray *array(JsonObject *o, const char *name) {
	JsonNode *n = o ? json_object_get_member(o, name) : NULL;
	return n && JSON_NODE_HOLDS_ARRAY(n) ? json_node_get_array(n) : NULL;
}

static guint count(JsonArray *a) {
	return a ? json_array_get_length(a) : 0;
}

static JsonObject *item(JsonArray *a, guint i) {
	JsonNode *n = json_array_get_element(a, i);
	return JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : NULL;
}

static JsonArray *listing(const char *what) {
	return s.state && JSON_NODE_HOLDS_OBJECT(s.state) ? array(json_node_get_object(s.state), what) : NULL;
}

// ---- pactl ----------------------------------------------------------------------------------

static void pactl(const char *a, const char *b, const char *c, const char *d) {
	const char *argv[] = {"pactl", a, b, c, d, NULL};
	spawn_detached(argv);
}

static GSubprocess *start(const char *const *argv) {
	g_autoptr(GSubprocessLauncher) l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	// In English, and with dots in its numbers: the JSON is broken otherwise.
	g_subprocess_launcher_setenv(l, "LC_ALL", "C.UTF-8", TRUE);
	return g_subprocess_launcher_spawnv(l, argv, NULL);
}

// ---- volumes --------------------------------------------------------------------------------

static void mute_icon(Vol *v) {
	gboolean mic = v->kind[0] == 's' && v->kind[1] == 'o';
	double pc = gtk_range_get_value(GTK_RANGE(v->scale));
	const char *icon = mic ? (v->muted ? "microphone-sensitivity-muted-symbolic" : "microphone-sensitivity-high-symbolic")
		: v->muted || pc < 1 ? "audio-volume-muted-symbolic"
		: pc < 34			 ? "audio-volume-low-symbolic"
		: pc < 67			 ? "audio-volume-medium-symbolic"
							 : "audio-volume-high-symbolic";
	gtk_button_set_icon_name(GTK_BUTTON(v->mute), icon);
	gtk_widget_set_tooltip_text(v->mute, v->muted ? "Unmute" : "Mute");
}

static gboolean vol_send(gpointer data) {
	Vol *v = data;
	v->send_id = 0;
	if (!v->target)
		return G_SOURCE_REMOVE;
	g_autofree char *verb = g_strdup_printf("set-%s-volume", v->kind);
	double raw = gtk_range_get_value(GTK_RANGE(v->scale)) / 100 * 65536;
	double bal = v->balance && v->stereo ? gtk_range_get_value(GTK_RANGE(v->balance)) : 0;
	g_autofree char *left = g_strdup_printf("%d", (int)lround(raw * (bal > 0 ? 1 - bal : 1)));
	g_autofree char *right = g_strdup_printf("%d", (int)lround(raw * (bal < 0 ? 1 + bal : 1)));
	pactl(verb, v->target, left, bal != 0 ? right : NULL);
	return G_SOURCE_REMOVE;
}

static void set_mute(Vol *v, gboolean mute) {
	if (!v->target)
		return;
	g_autofree char *verb = g_strdup_printf("set-%s-mute", v->kind);
	pactl(verb, v->target, mute ? "1" : "0", NULL);
	v->muted = mute;
	v->hold = g_get_monotonic_time() + 700 * 1000;
	mute_icon(v);
}

static void on_scale(GtkRange *scale, gpointer data) {
	Vol *v = data;
	if (s.filling)
		return;
	v->hold = g_get_monotonic_time() + 700 * 1000;
	if (!v->send_id)
		v->send_id = g_timeout_add(60, vol_send, v); // not for every pixel of a drag
	if (v->muted && GTK_WIDGET(scale) == v->scale && gtk_range_get_value(scale) > 0)
		set_mute(v, FALSE);
	mute_icon(v);
}

static void on_mute(GtkButton *button, gpointer data) {
	Vol *v = data;
	set_mute(v, !v->muted);
}

static char *percent(GtkScale *scale, double value, gpointer _) {
	return g_strdup_printf("%.0f %%", value);
}

GtkWidget *new_slider(double min, double max, double step) {
	GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, min, max, step);
	gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
	gtk_widget_set_size_request(scale, 220, -1);
	// The wheel scrolls the page, whatever slider it passes over.
	g_autoptr(GListModel) all = gtk_widget_observe_controllers(scale);
	for (guint i = g_list_model_get_n_items(all); i-- > 0;) {
		g_autoptr(GtkEventController) c = g_list_model_get_item(all, i);
		if (GTK_IS_EVENT_CONTROLLER_SCROLL(c))
			gtk_widget_remove_controller(scale, c);
	}
	return scale;
}

static GtkWidget *vol_new(Vol *v, const char *kind) {
	v->kind = kind;
	GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	v->mute = gtk_button_new();
	gtk_widget_add_css_class(v->mute, "flat");
	g_signal_connect(v->mute, "clicked", G_CALLBACK(on_mute), v);
	v->scale = new_slider(0, 100, 1);
	gtk_scale_set_draw_value(GTK_SCALE(v->scale), TRUE);
	gtk_scale_set_value_pos(GTK_SCALE(v->scale), GTK_POS_RIGHT);
	gtk_scale_set_format_value_func(GTK_SCALE(v->scale), percent, NULL, NULL);
	g_signal_connect(v->scale, "value-changed", G_CALLBACK(on_scale), v);
	gtk_box_append(GTK_BOX(h), v->mute);
	gtk_box_append(GTK_BOX(h), v->scale);
	mute_icon(v);
	return h;
}

static void vol_clear(Vol *v) {
	g_clear_handle_id(&v->send_id, g_source_remove);
	g_clear_pointer(&v->target, g_free);
}

// `o`: the sink, stream … in pactl's list.
static void vol_fill(Vol *v, const char *target, JsonObject *o) {
	if (g_strcmp0(v->target, target)) { // another device now
		vol_clear(v);
		v->target = g_strdup(target);
		v->hold = 0;
	}
	if (g_get_monotonic_time() < v->hold)
		return;
	double ch[2] = {0, 0}, top = 0;
	guint n = 0;
	JsonObject *vol = object(o, "volume");
	if (vol) {
		JsonObjectIter it;
		const char *name; // not used, but json-glib 1.6 crashes without it
		JsonNode *node;
		json_object_iter_init_ordered(&it, vol);
		while (json_object_iter_next_ordered(&it, &name, &node)) {
			double x = JSON_NODE_HOLDS_OBJECT(node) ? MAX(integer(json_node_get_object(node), "value"), 0) / 65536.0 : 0;
			if (n < 2)
				ch[n] = x;
			top = MAX(top, x);
			n++;
		}
	}
	gtk_range_set_value(GTK_RANGE(v->scale), round(top * 100));
	v->muted = boolean(o, "mute");
	v->stereo = n == 2 && !g_strcmp0(str(o, "channel_map"), "front-left,front-right");
	if (v->balance && top > 0)
		gtk_range_set_value(GTK_RANGE(v->balance), ch[0] > ch[1] ? ch[1] / ch[0] - 1 : 1 - ch[0] / ch[1]);
	mute_icon(v);
}

void sound_set_loud(gboolean loud) {
	s.loud = loud;
	s.filling = TRUE;
	gtk_range_set_range(GTK_RANGE(s.out.scale), 0, loud ? 150 : 100);
	gtk_scale_clear_marks(GTK_SCALE(s.out.scale));
	if (loud)
		gtk_scale_add_mark(GTK_SCALE(s.out.scale), 100, GTK_POS_BOTTOM, NULL);
	s.filling = FALSE;
	if (s.open)
		refresh_soon();
}

// ---- output and input devices ---------------------------------------------------------------

static void clear_list(GtkWidget *list) {
	GtkWidget *c;
	while ((c = gtk_widget_get_first_child(list)))
		gtk_list_box_remove(GTK_LIST_BOX(list), c);
}

// Picked by its row: what to tell pactl hangs on the check button.
static void on_device(GtkCheckButton *c, gpointer kind) {
	if (s.filling || !gtk_check_button_get_active(c))
		return;
	const char *name = g_object_get_data(G_OBJECT(c), "device"), *port = g_object_get_data(G_OBJECT(c), "port");
	g_autofree char *def = g_strdup_printf("set-default-%s", (char *)kind);
	g_autofree char *set_port = g_strdup_printf("set-%s-port", (char *)kind);
	pactl(def, name, NULL, NULL);
	if (port)
		pactl(set_port, name, port, NULL);
}

static void on_device_row(GtkListBox *list, GtkListBoxRow *row, gpointer _) {
	GtkWidget *c = g_object_get_data(G_OBJECT(row), "check");
	if (c)
		gtk_check_button_set_active(GTK_CHECK_BUTTON(c), TRUE);
}

static const char *device_icon(const char *type, gboolean input, JsonObject *props) {
	const char *bus = str(props, "device.bus");
	if (type && (strstr(type, "Head") || strstr(type, "Ear") || strstr(type, "Hand")))
		return input ? "audio-headset-symbolic" : "audio-headphones-symbolic";
	if (type && (strstr(type, "HDMI") || strstr(type, "TV")))
		return "video-display-symbolic";
	if (!g_strcmp0(bus, "bluetooth"))
		return "audio-headphones-symbolic";
	return input ? "audio-input-microphone-symbolic" : "audio-speakers-symbolic";
}

typedef struct {
	char *device, *port, *title, *subtitle;
	const char *icon;
	gboolean active;
} Choice;

static void choice_free(gpointer data) {
	Choice *c = data;
	g_free(c->device);
	g_free(c->port);
	g_free(c->title);
	g_free(c->subtitle);
	g_free(c);
}

static JsonObject *fill_devices(gboolean input) {
	JsonArray *all = listing(input ? "sources" : "sinks");
	const char *def = input ? s.def_source : s.def_sink;
	JsonObject *current = NULL;
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func(choice_free);
	GString *sig = g_string_new(NULL);
	for (guint i = 0; i < count(all); i++) {
		JsonObject *o = item(all, i);
		const char *name = o ? str(o, "name") : NULL, *desc = o ? str(o, "description") : NULL;
		if (!name)
			continue;
		JsonObject *props = object(o, "properties");
		const char *monitor = str(o, "monitor_source");
		if (input && ((monitor && *monitor) || !g_strcmp0(str(props, "device.class"), "monitor")))
			continue; // what an output plays
		gboolean is_def = !g_strcmp0(name, def);
		if (is_def)
			current = o;
		JsonArray *ports = array(o, "ports");
		const char *active = str(o, "active_port"), *card = str(props, "device.description");
		guint before = choices->len;
		for (guint j = 0; j < count(ports); j++) {
			JsonObject *p = item(ports, j);
			const char *pname = p ? str(p, "name") : NULL;
			gboolean in_use = pname && !g_strcmp0(pname, active);
			if (!pname || (!in_use && !g_strcmp0(str(p, "availability"), "not available"))) // unplugged
				continue;
			Choice *c = g_new0(Choice, 1);
			c->device = g_strdup(name);
			c->port = g_strdup(pname);
			c->title = g_strdup(str(p, "description") ? str(p, "description") : pname);
			c->subtitle = g_strdup(card ? card : desc);
			c->icon = device_icon(str(p, "type"), input, props);
			c->active = is_def && in_use;
			g_ptr_array_add(choices, c);
		}
		if (choices->len == before) { // a device without ports
			Choice *c = g_new0(Choice, 1);
			c->device = g_strdup(name);
			c->title = g_strdup(desc ? desc : name);
			c->icon = device_icon(NULL, input, props);
			c->active = is_def;
			g_ptr_array_add(choices, c);
		}
	}
	for (guint i = 0; i < choices->len; i++) {
		Choice *c = g_ptr_array_index(choices, i);
		g_string_append_printf(sig, "%s|%s|%s|%s\n", c->device, c->port ? c->port : "", c->title, c->subtitle ? c->subtitle : "");
	}

	GtkWidget *list = input ? s.in_list : s.out_list;
	char **old = input ? &s.in_sig : &s.out_sig;
	if (g_strcmp0(*old, sig->str)) {
		g_free(*old);
		*old = g_strdup(sig->str);
		clear_list(list);
		GtkWidget *first = NULL;
		for (guint i = 0; i < choices->len; i++) {
			Choice *c = g_ptr_array_index(choices, i);
			LiveRow r = live_row(c->icon);
			live_row_text(&r, c->title, c->subtitle);
			GtkWidget *check = live_row_add(&r, gtk_check_button_new());
			if (first)
				gtk_check_button_set_group(GTK_CHECK_BUTTON(check), GTK_CHECK_BUTTON(first));
			else
				first = check;
			g_object_set_data_full(G_OBJECT(check), "device", g_strdup(c->device), g_free);
			g_object_set_data_full(G_OBJECT(check), "port", g_strdup(c->port), g_free);
			g_signal_connect(check, "toggled", G_CALLBACK(on_device), input ? "source" : "sink");
			g_object_set_data(G_OBJECT(r.row), "check", check);
			gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(r.row), TRUE);
			gtk_list_box_append(GTK_LIST_BOX(list), r.row);
		}
	}
	for (guint i = 0; i < choices->len; i++) {
		GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), i);
		Choice *c = g_ptr_array_index(choices, i);
		if (c->active)
			gtk_check_button_set_active(GTK_CHECK_BUTTON(g_object_get_data(G_OBJECT(row), "check")), TRUE);
	}
	gtk_widget_set_visible(list, choices->len > 0);
	g_string_free(sig, TRUE);
	return current;
}

// ---- programs -------------------------------------------------------------------------------

static void app_free(gpointer data) {
	App *a = data;
	gtk_list_box_remove(GTK_LIST_BOX(a->v.kind[1] == 'i' ? s.app_list : s.rec_list), a->r.row);
	vol_clear(&a->v);
	g_free(a->key);
	g_free(a);
}

static gboolean app_gone(gpointer key, gpointer data, gpointer _) {
	return !((App *)data)->seen;
}

// The installed program a sound is from: by its sandbox's id, or its binary.
static GAppInfo *app_info(JsonObject *props) {
	const char *id = str(props, "pipewire.access.portal.app_id"), *bin = str(props, "application.process.binary");
	g_autofree char *desktop = id ? g_strdup_printf("%s.desktop", id) : NULL;
	GAppInfo *found = NULL;
	GList *all = g_app_info_get_all();
	for (GList *l = all; l && !found; l = l->next) {
		const char *exe = g_app_info_get_executable(l->data);
		g_autofree char *base = exe ? g_path_get_basename(exe) : NULL;
		if (desktop ? !g_strcmp0(g_app_info_get_id(l->data), desktop) : bin && !g_strcmp0(base, bin) && g_app_info_should_show(l->data))
			found = g_object_ref(l->data);
	}
	g_list_free_full(all, g_object_unref);
	return found;
}

static void on_where_pick(GtkButton *b, gpointer data) {
	App *a = data;
	gboolean play = a->v.kind[1] == 'i';
	pactl(play ? "move-sink-input" : "move-source-output", a->v.target, g_object_get_data(G_OBJECT(b), "device"), NULL);
	gtk_menu_button_popdown(GTK_MENU_BUTTON(a->where));
}

static gboolean real_device(JsonObject *o, gboolean input) {
	const char *monitor = str(o, "monitor_source");
	return str(o, "name") && !(input && monitor && *monitor);
}

// The popover's filled each time it's opened.
static void where_menu(GtkMenuButton *m, gpointer data) {
	App *a = data;
	gboolean input = a->v.kind[1] != 'i';
	JsonArray *all = listing(input ? "sources" : "sinks");
	GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *title = gtk_label_new(input ? "Record from" : "Play on");
	gtk_widget_add_css_class(title, "dim-label");
	gtk_box_append(GTK_BOX(v), title);
	for (guint i = 0; i < count(all); i++) {
		JsonObject *o = item(all, i);
		if (!o || !real_device(o, input))
			continue;
		GtkWidget *b = gtk_button_new_with_label(str(o, "description") ? str(o, "description") : str(o, "name"));
		gtk_widget_add_css_class(b, "flat");
		gtk_widget_set_halign(gtk_button_get_child(GTK_BUTTON(b)), GTK_ALIGN_START);
		g_object_set_data_full(G_OBJECT(b), "device", g_strdup(str(o, "name")), g_free);
		g_signal_connect(b, "clicked", G_CALLBACK(on_where_pick), a);
		gtk_box_append(GTK_BOX(v), b);
	}
	GtkWidget *pop = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(pop), v);
	gtk_menu_button_set_popover(m, pop);
}

static App *app_new(const char *key, gboolean play, JsonObject *props) {
	App *a = g_new0(App, 1);
	a->key = g_strdup(key);
	const char *name = str(props, "application.name"), *media = str(props, "media.name");
	g_autoptr(GAppInfo) info = app_info(props);
	if (info)
		name = g_app_info_get_display_name(info);
	if (!name)
		name = str(props, "node.name");
	a->r = live_row("audio-x-generic-symbolic");
	GIcon *icon = info ? g_app_info_get_icon(info) : NULL;
	if (icon)
		gtk_image_set_from_gicon(GTK_IMAGE(a->r.icon), icon);
	gtk_image_set_pixel_size(GTK_IMAGE(a->r.icon), icon ? 24 : 16);
	// What's playing, when it says something.
	static const char *const dull[] = {"playStream", "recStream", "AudioStream", "Playback", "Playback Stream", "playback",
		"audio-src", "RecordStream", "Record Stream", "record", NULL};
	gboolean say = media && *media && g_strcmp0(media, name) && !g_strv_contains(dull, media);
	live_row_text(&a->r, name ? name : "Something", say ? media : NULL);
	gtk_label_set_wrap(GTK_LABEL(a->r.subtitle), FALSE);
	gtk_label_set_ellipsize(GTK_LABEL(a->r.subtitle), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(a->r.subtitle), 18);
	gtk_label_set_max_width_chars(GTK_LABEL(a->r.title), 18);
	live_row_add(&a->r, vol_new(&a->v, play ? "sink-input" : "source-output"));
	a->where = live_row_add(&a->r, gtk_menu_button_new());
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(a->where), "view-more-symbolic");
	gtk_widget_add_css_class(a->where, "flat");
	gtk_widget_set_tooltip_text(a->where, play ? "Play on…" : "Record from…");
	gtk_menu_button_set_create_popup_func(GTK_MENU_BUTTON(a->where), where_menu, a, NULL);
	gtk_list_box_append(GTK_LIST_BOX(play ? s.app_list : s.rec_list), a->r.row);
	g_hash_table_insert(s.apps, a->key, a);
	return a;
}

// Returns how many there are.
static guint fill_apps(gboolean play) {
	JsonArray *all = listing(play ? "sink_inputs" : "source_outputs"), *devices = listing(play ? "sinks" : "sources");
	guint n_devices = 0, n = 0;
	for (guint i = 0; i < count(devices); i++)
		n_devices += item(devices, i) && real_device(item(devices, i), !play);
	for (guint i = 0; i < count(all); i++) {
		JsonObject *o = item(all, i);
		JsonObject *props = o ? object(o, "properties") : NULL;
		gint64 index = o ? integer(o, "index") : -1;
		if (index < 0 || !props || !g_strcmp0(str(props, "application.name"), METER))
			continue;
		g_autofree char *number = g_strdup_printf("%" G_GINT64_FORMAT, index);
		g_autofree char *key = g_strdup_printf("%s %s", play ? "p" : "r", number);
		App *a = g_hash_table_lookup(s.apps, key);
		if (!a)
			a = app_new(key, play, props);
		a->seen = TRUE;
		vol_fill(&a->v, number, o);
		gtk_widget_set_visible(a->where, n_devices > 1);
		n++;
	}
	return n;
}

// ---- sound cards ----------------------------------------------------------------------------

static void on_profile(GObject *dd, GParamSpec *ps, gpointer _) {
	char **ids = g_object_get_data(dd, "ids");
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!s.filling && i < g_strv_length(ids))
		pactl("set-card-profile", g_object_get_data(dd, "card"), ids[i], NULL);
}

static void fill_cards(void) {
	JsonArray *all = listing("cards");
	GString *sig = g_string_new(NULL);
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	for (int pass = 0; pass < 2; pass++) { // what it'd look like; then, if that's new, the rows
		if (pass == 1) {
			if (!g_strcmp0(s.card_sig, sig->str))
				break;
			g_free(s.card_sig);
			s.card_sig = g_strdup(sig->str);
			clear_list(s.card_list);
		}
		for (guint i = 0; i < count(all); i++) {
			JsonObject *o = item(all, i);
			JsonObject *profiles = o ? object(o, "profiles") : NULL;
			const char *name = o ? str(o, "name") : NULL, *active = o ? str(o, "active_profile") : NULL;
			if (!profiles || !name)
				continue;
			g_autoptr(GPtrArray) ids = g_ptr_array_new(), labels = g_ptr_array_new();
			guint useful = 0, selected = 0;
			JsonObjectIter it;
			const char *id;
			JsonNode *node;
			json_object_iter_init_ordered(&it, profiles);
			while (json_object_iter_next_ordered(&it, &id, &node)) {
				JsonObject *p = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
				gboolean on = !g_strcmp0(id, active);
				if (!p || (!on && !boolean(p, "available")))
					continue;
				useful += strcmp(id, "off") && strcmp(id, "pro-audio");
				if (on)
					selected = ids->len;
				g_ptr_array_add(ids, (char *)id);
				g_ptr_array_add(labels, (char *)(str(p, "description") ? str(p, "description") : id));
			}
			if (!useful) // nothing plugged in
				continue;
			g_ptr_array_add(ids, NULL);
			g_ptr_array_add(labels, NULL);
			if (pass == 0) {
				g_autofree char *line = g_strjoinv("|", (char **)ids->pdata);
				g_string_append_printf(sig, "%s: %s @%u\n", name, line, selected);
				continue;
			}
			JsonObject *props = object(o, "properties");
			const char *desc = str(props, "device.description");
			GtkWidget *dd = gtk_drop_down_new_from_strings((const char *const *)labels->pdata);
			g_object_set_data_full(G_OBJECT(dd), "ids", g_strdupv((char **)ids->pdata), (GDestroyNotify)g_strfreev);
			g_object_set_data_full(G_OBJECT(dd), "card", g_strdup(name), g_free);
			gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), selected);
			g_signal_connect(dd, "notify::selected", G_CALLBACK(on_profile), NULL);
			LiveRow r = live_row(!g_strcmp0(str(props, "device.bus"), "bluetooth") ? "bluetooth-active-symbolic" : "audio-card-symbolic");
			live_row_text(&r, desc ? desc : name, NULL);
			live_row_add(&r, dd);
			gtk_list_box_append(GTK_LIST_BOX(s.card_list), r.row);
		}
	}
	g_string_free(sig, TRUE);
	gboolean any = gtk_widget_get_first_child(s.card_list) != NULL;
	gtk_widget_set_visible(s.card_heading, any);
	gtk_widget_set_visible(s.card_list, any);
}

// ---- reading it all -------------------------------------------------------------------------

static void fill(void) {
	s.filling = TRUE;
	JsonObject *out = fill_devices(FALSE), *in = fill_devices(TRUE);
	gtk_widget_set_visible(s.out_vol_list, out != NULL);
	if (out)
		vol_fill(&s.out, str(out, "name"), out);
	gtk_widget_set_visible(s.balance_row, out && s.out.stereo);
	gtk_widget_set_visible(s.in_heading, in != NULL || gtk_widget_get_visible(s.in_list));
	gtk_widget_set_visible(s.in_vol_list, in != NULL);
	if (in)
		vol_fill(&s.in, str(in, "name"), in);

	GHashTableIter it;
	gpointer v;
	g_hash_table_iter_init(&it, s.apps);
	while (g_hash_table_iter_next(&it, NULL, &v))
		((App *)v)->seen = FALSE;
	guint playing = fill_apps(TRUE), recording = fill_apps(FALSE);
	g_hash_table_foreach_remove(s.apps, app_gone, NULL);
	gtk_widget_set_visible(s.app_heading, playing > 0);
	gtk_widget_set_visible(s.app_list, playing > 0);
	gtk_widget_set_visible(s.rec_heading, recording > 0);
	gtk_widget_set_visible(s.rec_list, recording > 0);
	fill_cards();
	gtk_label_set_text(GTK_LABEL(s.note), !s.state ? "The sound system isn't answering." : !out ? "No sound device found." : "");
	gtk_widget_set_visible(s.note, !s.state || !out);
	s.filling = FALSE;
}

static JsonNode *output_of(GObject *src, GAsyncResult *res, gboolean *cancelled) {
	g_autofree char *text = NULL;
	g_autoptr(GError) err = NULL;
	gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &text, NULL, &err);
	*cancelled = g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	return ok && text && *text ? json_from_string(text, NULL) : NULL;
}

static void read_end(void) {
	s.reading = FALSE;
	if (s.again) {
		s.again = FALSE;
		refresh_soon();
	}
}

static void on_list(GObject *src, GAsyncResult *res, gpointer _) {
	gboolean cancelled;
	JsonNode *n = output_of(src, res, &cancelled);
	if (cancelled) {
		g_clear_pointer(&n, json_node_unref);
		return;
	}
	g_clear_pointer(&s.state, json_node_unref);
	s.state = n;
	fill();
	read_end();
}

static void on_info(GObject *src, GAsyncResult *res, gpointer _) {
	gboolean cancelled;
	g_autoptr(JsonNode) n = output_of(src, res, &cancelled);
	if (cancelled)
		return;
	JsonObject *o = n && JSON_NODE_HOLDS_OBJECT(n) ? json_node_get_object(n) : NULL;
	g_free(s.def_sink);
	g_free(s.def_source);
	s.def_sink = g_strdup(str(o, "default_sink_name"));
	s.def_source = g_strdup(str(o, "default_source_name"));
	const char *const argv[] = {"pactl", "-f", "json", "list", NULL};
	g_autoptr(GSubprocess) p = start(argv);
	if (p)
		g_subprocess_communicate_utf8_async(p, NULL, s.cancel, on_list, NULL);
	else
		read_end();
}

static gboolean refresh(gpointer _) {
	s.refresh_id = 0;
	if (s.reading) {
		s.again = TRUE;
		return G_SOURCE_REMOVE;
	}
	const char *const argv[] = {"pactl", "-f", "json", "info", NULL};
	g_autoptr(GSubprocess) p = start(argv);
	if (p) {
		s.reading = TRUE;
		g_subprocess_communicate_utf8_async(p, NULL, s.cancel, on_info, NULL);
	} else {
		fill();
	}
	return G_SOURCE_REMOVE;
}

static void refresh_soon(void) {
	if (s.open && !s.refresh_id)
		s.refresh_id = g_timeout_add(80, refresh, NULL);
}

static void on_event(GObject *src, GAsyncResult *res, gpointer _) {
	g_autofree char *line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
	if (!line) // closed
		return;
	if (!strstr(line, " on client")) // pactl itself is one
		refresh_soon();
	g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, s.cancel, on_event, NULL);
}

// ---- the microphone's level -----------------------------------------------------------------

static void on_level(GObject *src, GAsyncResult *res, gpointer _) {
	gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, NULL);
	if (n <= 0)
		return;
	const gint16 *x = (const gint16 *)s.buf;
	int peak = 1;
	for (gssize i = 0; i < n / 2; i++)
		peak = MAX(peak, ABS((int)x[i]));
	double level = CLAMP(1 + 20 * log10(peak / 32768.0) / 60, 0, 1); // -60 dB … 0
	s.shown_level = MAX(level, s.shown_level * 0.8);
	gtk_level_bar_set_value(GTK_LEVEL_BAR(s.level), s.shown_level);
	g_input_stream_read_async(G_INPUT_STREAM(src), s.buf, sizeof s.buf, G_PRIORITY_DEFAULT, s.cancel, on_level, NULL);
}

static void start_meter(void) {
	// Without a device it follows the one in use.
	const char *const argv[] = {"parec", "-n", METER, "--raw", "--format=s16le", "--rate=8000", "--channels=1", "--latency-msec=50", NULL};
	s.meter = start(argv);
	if (s.meter)
		g_input_stream_read_async(g_subprocess_get_stdout_pipe(s.meter), s.buf, sizeof s.buf, G_PRIORITY_DEFAULT, s.cancel, on_level, NULL);
}

// ---- opening and closing the page -----------------------------------------------------------

static void on_open(GtkWidget *page, gpointer _) {
	if (s.open)
		return;
	s.open = TRUE;
	s.cancel = g_cancellable_new();
	const char *const argv[] = {"pactl", "subscribe", NULL};
	s.watch = start(argv);
	if (s.watch) {
		g_autoptr(GDataInputStream) in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(s.watch));
		g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, s.cancel, on_event, NULL);
	}
	start_meter();
	refresh(NULL);
}

static void on_close(GtkWidget *page, gpointer _) {
	if (!s.open)
		return;
	s.open = s.reading = s.again = FALSE;
	g_cancellable_cancel(s.cancel);
	g_clear_object(&s.cancel);
	g_clear_handle_id(&s.refresh_id, g_source_remove);
	if (s.watch)
		g_subprocess_force_exit(s.watch);
	if (s.meter)
		g_subprocess_force_exit(s.meter);
	g_clear_object(&s.watch);
	g_clear_object(&s.meter);
}

static void on_test(GtkButton *b, gpointer left) {
	const char *argv[] = {"paplay", left ? "--channel-map=front-left" : "--channel-map=front-right",
		left ? SAMPLES "Front_Left.wav" : SAMPLES "Front_Right.wav", NULL};
	spawn_detached(argv);
}

GtkWidget *sound_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	s.apps = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, app_free);

	add_heading(column, "Output");
	s.note = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(s.note), 0);
	gtk_widget_set_visible(s.note, FALSE);
	gtk_box_append(GTK_BOX(column), s.note);
	s.out_list = new_list();
	g_signal_connect(s.out_list, "row-activated", G_CALLBACK(on_device_row), NULL);
	gtk_box_append(GTK_BOX(column), s.out_list);
	s.out_vol_list = new_list();
	gtk_widget_set_margin_top(s.out_vol_list, 10);
	gtk_box_append(GTK_BOX(column), s.out_vol_list);
	gtk_list_box_append(GTK_LIST_BOX(s.out_vol_list), make_row("Volume", NULL, vol_new(&s.out, "sink")));
	s.out.balance = new_slider(-1, 1, 0.05);
	gtk_scale_add_mark(GTK_SCALE(s.out.balance), 0, GTK_POS_BOTTOM, NULL);
	gtk_scale_add_mark(GTK_SCALE(s.out.balance), 0, GTK_POS_TOP, NULL);
	g_signal_connect(s.out.balance, "value-changed", G_CALLBACK(on_scale), &s.out);
	GtkWidget *bal = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	for (int i = 0; i < 2; i++) {
		GtkWidget *l = gtk_label_new(i ? "Right" : "Left");
		gtk_widget_add_css_class(l, "dim-label");
		if (i)
			gtk_box_append(GTK_BOX(bal), s.out.balance);
		gtk_box_append(GTK_BOX(bal), l);
	}
	s.balance_row = make_row("Balance", NULL, bal);
	gtk_list_box_append(GTK_LIST_BOX(s.out_vol_list), s.balance_row);
	if (g_file_test(SAMPLES "Front_Left.wav", G_FILE_TEST_EXISTS)) {
		GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		for (int i = 0; i < 2; i++) {
			GtkWidget *t = gtk_button_new_with_label(i ? "Right" : "Left");
			g_signal_connect(t, "clicked", G_CALLBACK(on_test), GINT_TO_POINTER(!i));
			gtk_box_append(GTK_BOX(h), t);
		}
		gtk_list_box_append(GTK_LIST_BOX(s.out_vol_list), make_row("Test speakers", NULL, h));
	}

	s.in_heading = add_heading(column, "Input");
	s.in_list = new_list();
	g_signal_connect(s.in_list, "row-activated", G_CALLBACK(on_device_row), NULL);
	gtk_box_append(GTK_BOX(column), s.in_list);
	s.in_vol_list = new_list();
	gtk_widget_set_margin_top(s.in_vol_list, 10);
	gtk_box_append(GTK_BOX(column), s.in_vol_list);
	gtk_list_box_append(GTK_LIST_BOX(s.in_vol_list), make_row("Microphone volume", NULL, vol_new(&s.in, "source")));
	s.level = gtk_level_bar_new();
	gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(s.level), GTK_LEVEL_BAR_OFFSET_LOW);
	gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(s.level), GTK_LEVEL_BAR_OFFSET_HIGH);
	gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(s.level), GTK_LEVEL_BAR_OFFSET_FULL);
	gtk_widget_set_size_request(s.level, 220, -1);
	gtk_list_box_append(GTK_LIST_BOX(s.in_vol_list), make_row("Level", "Say something; only listens while this page is open", s.level));

	s.app_heading = add_heading(column, "Apps playing sound");
	s.app_list = new_list();
	gtk_box_append(GTK_BOX(column), s.app_list);
	s.rec_heading = add_heading(column, "Apps using the microphone");
	s.rec_list = new_list();
	gtk_box_append(GTK_BOX(column), s.rec_list);
	s.card_heading = add_heading(column, "Sound cards");
	s.card_list = new_list();
	gtk_box_append(GTK_BOX(column), s.card_list);
	options_into(column, "sound");

	GtkWidget *const hide[] = {s.in_heading, s.in_vol_list, s.out_vol_list, s.app_heading, s.app_list, s.rec_heading, s.rec_list,
		s.card_heading, s.card_list};
	for (guint i = 0; i < G_N_ELEMENTS(hide); i++)
		gtk_widget_set_visible(hide[i], FALSE);
	g_signal_connect(scroll, "map", G_CALLBACK(on_open), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_close), NULL);
	return scroll;
}
