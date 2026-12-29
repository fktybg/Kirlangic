#include <gtk/gtk.h>
#include <string.h>

typedef struct {
    int use_textview;
} AppOpts;

static void on_activate(GtkApplication *app, gpointer user_data) {
    const AppOpts *opts = (const AppOpts *)user_data;
    GtkWidget *win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win),
                         opts->use_textview ? "R0_bos_textview" : "R0_bos_gtk");
    gtk_window_set_default_size(GTK_WINDOW(win), 1024, 720);

    if (opts->use_textview) {
        GtkWidget *sw = gtk_scrolled_window_new();
        GtkWidget *tv = gtk_text_view_new();
        gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);

        GString *s = g_string_sized_new(24000);
        for (int i = 1; i <= 100; i++) {
            g_string_append_printf(
                s,
                "Paragraf %d: Kırlangıç bellek ölçüm referans metni — Türkçe "
                "karakterler (Ç, ğ, İ, ö, Ş, ü, ₺) ve tipik bir makale satırı "
                "ile GtkTextView taban maliyetini ölçmek için oluşturulmuştur.\n\n",
                i);
        }
        GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
        gtk_text_buffer_set_text(buf, s->str, (gint)s->len);
        g_string_free(s, TRUE);

        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sw), tv);
        gtk_window_set_child(GTK_WINDOW(win), sw);
    }

    gtk_window_present(GTK_WINDOW(win));
}

int main(int argc, char **argv) {
    AppOpts opts = {0};
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--textview") == 0) opts.use_textview = 1;
    }
    GtkApplication *app =
        gtk_application_new("dev.kirlangic.r0", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &opts);
    char *gtk_argv[] = { argv[0], NULL };
    int rc = g_application_run(G_APPLICATION(app), 1, gtk_argv);
    g_object_unref(app);
    return rc;
}
