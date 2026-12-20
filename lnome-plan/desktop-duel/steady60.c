// a 1280x720 window that changes completely with every frame the desktop asks for, like a video
#include <gtk/gtk.h>
static int n;
static void d(GtkDrawingArea*a,cairo_t*c,int w,int h,gpointer p){cairo_set_source_rgb(c,(n%60)/60.0,.4,.6);cairo_paint(c);cairo_set_source_rgb(c,1,1,1);cairo_rectangle(c,n*7%w,h/3,80,80);cairo_fill(c);}
static gboolean t(GtkWidget*w,GdkFrameClock*c,gpointer p){n++;gtk_widget_queue_draw(w);return G_SOURCE_CONTINUE;}
static gboolean s(gpointer p){static int o;g_print("%d pictures/s\n",n-o);o=n;return G_SOURCE_CONTINUE;}
static void a(GtkApplication*g){GtkWidget*w=gtk_application_window_new(g),*x=gtk_drawing_area_new();gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(x),d,0,0);gtk_window_set_child(GTK_WINDOW(w),x);gtk_window_set_default_size(GTK_WINDOW(w),1280,720);gtk_window_present(GTK_WINDOW(w));g_print("%s\n",G_OBJECT_TYPE_NAME(gtk_native_get_renderer(GTK_NATIVE(w))));gtk_widget_add_tick_callback(x,t,0,0);g_timeout_add(1000,s,0);}
int main(int c,char**v){setvbuf(stdout,0,_IOLBF,0);GtkApplication*g=gtk_application_new(0,G_APPLICATION_NON_UNIQUE);g_signal_connect(g,"activate",G_CALLBACK(a),0);return g_application_run(G_APPLICATION(g),c,v);}
