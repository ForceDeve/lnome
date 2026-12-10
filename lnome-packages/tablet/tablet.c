// lnome-tablet: the Drawing Tablet page of lnome Settings: which screen a tablet draws on, and a
// place to try the pen. The settings end up in niri's input { tablet }.
#include "page.h"

#include <json-glib/json-glib.h>
#include <string.h>

#define MAX_POINTS 20000

static struct {
	GtkWidget *status, *where, *area;
	GPtrArray *ids; // char*, what each item of `where` stands for: "all", "focused" or a monitor
	GFileMonitor *devices;
	guint scan_id;
	gboolean filling;
	GArray *points;
} t;

typedef struct {
	float x, y, width;
	gboolean starts; // a new line
} Point;

// ---- the tablets plugged in -----------------------------------------------------------------

// udev's word on an input device.
static gboolean udev_says(const char *number, const char *what) {
	g_autofree char *path = g_strconcat("/run/udev/data/c", number, NULL);
	g_autofree char *text = NULL;
	return g_file_get_contents(path, &text, NULL, NULL) && strstr(text, what);
}

static gboolean scan(gpointer _) {
	t.scan_id = 0;
	GString *names = g_string_new(NULL);
	g_autoptr(GDir) dir = g_dir_open("/sys/class/input", 0, NULL);
	const char *e;
	while (dir && (e = g_dir_read_name(dir))) {
		if (!g_str_has_prefix(e, "event"))
			continue;
		g_autofree char *dev_path = g_strdup_printf("/sys/class/input/%s/dev", e);
		g_autofree char *name_path = g_strdup_printf("/sys/class/input/%s/device/name", e);
		g_autofree char *number = NULL, *name = NULL;
		if (!g_file_get_contents(dev_path, &number, NULL, NULL) || !g_file_get_contents(name_path, &name, NULL, NULL))
			continue;
		g_strstrip(number);
		g_strstrip(name);
		if (!udev_says(number, "E:ID_INPUT_TABLET=1\n") || udev_says(number, "E:ID_INPUT_TABLET_PAD=1\n"))
			continue;
		if (g_str_has_suffix(name, " Pen"))
			name[strlen(name) - 4] = '\0';
		g_string_append_printf(names, "%s%s", names->len ? ", " : "", name);
	}
	gtk_label_set_text(GTK_LABEL(t.status), names->len ? names->str : "None plugged in. What's set here is for when one is.");
	g_string_free(names, TRUE);
	return G_SOURCE_REMOVE;
}

static void on_devices(GFileMonitor *m, GFile *f, GFile *other, GFileMonitorEvent e, gpointer _) {
	if (t.scan_id)
		g_source_remove(t.scan_id);
	t.scan_id = g_timeout_add(800, scan, NULL); // udev needs a moment
}

// ---- the screen it draws on -----------------------------------------------------------------

static void add_place(GtkStringList *list, const char *id, const char *label) {
	gtk_string_list_append(list, label);
	g_ptr_array_add(t.ids, g_strdup(id));
}

static const char *text_of(JsonObject *o, const char *name) {
	JsonNode *n = json_object_get_member(o, name);
	return n && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING ? json_node_get_string(n) : NULL;
}

static void fill_places(const char *json) {
	t.filling = TRUE;
	g_autofree char *now = ui_get("tablet", "output");
	g_ptr_array_set_size(t.ids, 0);
	GtkStringList *list = gtk_string_list_new(NULL);
	add_place(list, "all", "All screens together");
	add_place(list, "focused", "The screen you're working on");
	g_autoptr(JsonNode) root = json ? json_from_string(json, NULL) : NULL;
	if (root && JSON_NODE_HOLDS_OBJECT(root)) {
		g_autoptr(GList) names = json_object_get_members(json_node_get_object(root));
		for (GList *l = names; l; l = l->next) {
			JsonNode *n = json_object_get_member(json_node_get_object(root), l->data);
			if (!JSON_NODE_HOLDS_OBJECT(n))
				continue;
			JsonObject *o = json_node_get_object(n);
			const char *make = text_of(o, "make"), *model = text_of(o, "model"), *serial = text_of(o, "serial");
			// As niri knows a monitor wherever it's plugged in.
			g_autofree char *id = g_strdup_printf("%s %s %s", make ? make : "Unknown", model ? model : "Unknown",
				serial ? serial : "Unknown");
			g_autofree char *label = g_strdup_printf("%s (%s)", model ? model : "Screen", (char *)l->data);
			add_place(list, id, label);
		}
	}
	guint selected = 0;
	for (guint i = 0; i < t.ids->len; i++)
		if (!g_strcmp0(g_ptr_array_index(t.ids, i), now))
			selected = i;
	if (now && *now && !selected && strcmp(now, "all")) { // not connected
		g_autofree char *label = g_strdup_printf("%s (not connected)", now);
		selected = t.ids->len;
		add_place(list, now, label);
	}
	gtk_drop_down_set_model(GTK_DROP_DOWN(t.where), G_LIST_MODEL(list));
	g_object_unref(list);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(t.where), selected);
	t.filling = FALSE;
}

static void on_outputs(GObject *src, GAsyncResult *res, gpointer _) {
	g_autofree char *out = NULL;
	g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, NULL);
	fill_places(out);
}

static void on_where(GObject *dd, GParamSpec *ps, gpointer _) {
	guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
	if (!t.filling && i < t.ids->len)
		ui_set("tablet", "output", g_ptr_array_index(t.ids, i));
}

// ---- trying the pen -------------------------------------------------------------------------

static void add_point(GtkGestureStylus *g, double x, double y, gboolean starts) {
	double pressure = 0.5;
	gtk_gesture_stylus_get_axis(g, GDK_AXIS_PRESSURE, &pressure);
	Point p = {x, y, 0.5 + 9 * pressure, starts};
	if (t.points->len < MAX_POINTS)
		g_array_append_val(t.points, p);
	gtk_widget_queue_draw(t.area);
}

static void on_down(GtkGestureStylus *g, double x, double y, gpointer _) {
	add_point(g, x, y, TRUE);
}

static void on_motion(GtkGestureStylus *g, double x, double y, gpointer _) {
	add_point(g, x, y, t.points->len == 0);
}

static void draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer _) {
	GdkRGBA c;
	gtk_style_context_get_color(gtk_widget_get_style_context(GTK_WIDGET(area)), &c);
	gdk_cairo_set_source_rgba(cr, &c);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	for (guint i = 0; i < t.points->len; i++) {
		Point *p = &g_array_index(t.points, Point, i), *q = p->starts || !i ? p : p - 1;
		cairo_set_line_width(cr, p->width);
		cairo_move_to(cr, q->x, q->y);
		cairo_line_to(cr, p->x, p->y);
		cairo_stroke(cr);
	}
}

static void on_clear(GtkButton *b, gpointer _) {
	g_array_set_size(t.points, 0);
	gtk_widget_queue_draw(t.area);
}

// ---- the page -------------------------------------------------------------------------------

static void on_map(GtkWidget *page, gpointer _) {
	scan(NULL);
	g_autoptr(GFile) f = g_file_new_for_path("/dev/input");
	t.devices = g_file_monitor_directory(f, G_FILE_MONITOR_NONE, NULL, NULL);
	if (t.devices)
		g_signal_connect(t.devices, "changed", G_CALLBACK(on_devices), NULL);
	g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "niri", "msg",
		"--json", "outputs", NULL);
	if (p)
		g_subprocess_communicate_utf8_async(p, NULL, NULL, on_outputs, NULL);
}

static void on_unmap(GtkWidget *page, gpointer _) {
	g_clear_object(&t.devices);
	g_clear_handle_id(&t.scan_id, g_source_remove);
}

static GtkWidget *tablet_page(void) {
	GtkWidget *column;
	GtkWidget *scroll = new_page(&column);
	t.ids = g_ptr_array_new_with_free_func(g_free);
	t.points = g_array_new(FALSE, FALSE, sizeof(Point));

	add_heading(column, "Tablet");
	GtkWidget *list = new_list();
	gtk_box_append(GTK_BOX(column), list);
	t.status = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(t.status), TRUE);
	gtk_label_set_max_width_chars(GTK_LABEL(t.status), 34);
	gtk_label_set_xalign(GTK_LABEL(t.status), 1);
	gtk_widget_add_css_class(t.status, "dim-label");
	gtk_list_box_append(GTK_LIST_BOX(list), make_row("Plugged in", NULL, t.status));
	t.where = gtk_drop_down_new(NULL, NULL);
	g_signal_connect(t.where, "notify::selected", G_CALLBACK(on_where), NULL);
	gtk_list_box_append(GTK_LIST_BOX(list),
		make_row("Draws on", "On a single screen, circles stay round: part of the tablet may go unused", t.where));
	fill_places(NULL);

	options_into(column, "tablet");

	add_heading(column, "Try the pen");
	GtkWidget *frame = new_list();
	gtk_box_append(GTK_BOX(column), frame);
	t.area = gtk_drawing_area_new();
	gtk_widget_set_size_request(t.area, -1, 220);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(t.area), draw, NULL, NULL);
	GtkGesture *pen = gtk_gesture_stylus_new();
	g_signal_connect(pen, "down", G_CALLBACK(on_down), NULL);
	g_signal_connect(pen, "motion", G_CALLBACK(on_motion), NULL);
	gtk_widget_add_controller(t.area, GTK_EVENT_CONTROLLER(pen));
	GtkWidget *row = gtk_list_box_row_new();
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), t.area);
	gtk_list_box_append(GTK_LIST_BOX(frame), row);
	GtkWidget *clear = gtk_button_new_with_label("Clear");
	g_signal_connect(clear, "clicked", G_CALLBACK(on_clear), NULL);
	gtk_list_box_append(GTK_LIST_BOX(frame), make_row("Press harder for a thicker line", NULL, clear));

	g_signal_connect(scroll, "map", G_CALLBACK(on_map), NULL);
	g_signal_connect(scroll, "unmap", G_CALLBACK(on_unmap), NULL);
	return scroll;
}

static void tablet_kdl(GString *s, GKeyFile *kf) {
	g_autofree char *output = settings_get_string(kf, "tablet", "output");
	g_string_append(s, "input {\n    tablet {\n");
	if (!settings_get_bool(kf, "tablet", "enabled"))
		g_string_append(s, "        off\n");
	if (settings_get_bool(kf, "tablet", "left-handed"))
		g_string_append(s, "        left-handed\n");
	if (!g_strcmp0(output, "focused"))
		g_string_append(s, "        map-to-focused-output\n");
	else if (output && *output && strcmp(output, "all") && !strpbrk(output, "\"\\\n"))
		g_string_append_printf(s, "        map-to-output \"%s\"\n", output);
	g_string_append(s, "    }\n}\n");
}

static const Option OPTS[] = {
	{"tablet", "enabled", OPT_BOOL, "true", 0, 0, 0, "Use the tablet", NULL, NULL, "Options", NULL},
	{"tablet", "left-handed", OPT_BOOL, "false", 0, 0, 0, "Left-handed", "The tablet is turned around: its buttons on the right",
	 NULL, "Options", "tablet.enabled"},
};

G_MODULE_EXPORT const LnomeSettingsPage lnome_settings_page = {
	.abi = LNOME_SETTINGS_ABI,
	.title = "Drawing Tablet",
	.sidebar = {"Devices", "tablet", "input-tablet-symbolic", "wacom pen stylus graphics draw huion xp-pen"},
	.options = OPTS,
	.n_options = G_N_ELEMENTS(OPTS),
	.page = tablet_page,
	.kdl = tablet_kdl,
};
