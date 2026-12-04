/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <gtk/gtk.h>

#include <spice-client-gtk.h>

static void test_widget_realize_without_channel(gconstpointer data)
{
    g_autoptr(SpiceSession) session = NULL;
    GtkWidget *window;
    SpiceDisplay *display;

    if (!GPOINTER_TO_INT(data)) {
        g_test_skip("No display to realize the widget on");
        return;
    }

    session = spice_session_new();
    window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    display = spice_display_new(session, 0);
    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(display));

    /* No display channel exists yet, as after a connection starts and
     * before the server sends its channel list. */
    gtk_widget_show_all(window);
    while (g_main_context_iteration(NULL, FALSE)) {
        continue;
    }
    g_assert_true(gtk_widget_get_realized(GTK_WIDGET(display)));

    gtk_widget_destroy(window);
    spice_session_disconnect(session);
    while (g_main_context_iteration(NULL, FALSE)) {
        continue;
    }
}

int main(int argc, char **argv)
{
    gboolean have_display;

    g_test_init(&argc, &argv, NULL);
    have_display = gtk_init_check(&argc, &argv);

    g_test_add_data_func("/widget/realize-without-channel",
                         GINT_TO_POINTER(have_display),
                         test_widget_realize_without_channel);

    return g_test_run();
}
