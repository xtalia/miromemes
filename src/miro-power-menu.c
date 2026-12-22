#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <gtk/gtk.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

static const struct {
    const char *mode;
    const char *label;
    const char *question;
} actions[] = {
    {"poweroff", "Выключить", "Выключить телефон?"},
    {"reboot", "Перезагрузить", "Перезагрузить в postmarketOS?"},
    {"recovery", "Recovery (TWRP)", "Один раз загрузить TWRP?"},
    {"bootloader", "Bootloader (Fastboot)", "Запросить Fastboot? Если запрос не сработает: выключите телефон, удерживайте Vol+ и подключите USB."},
};

static void select_action(GtkButton *button, GtkDialog *dialog)
{
    gtk_dialog_response(dialog, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "response")));
}

static void describe_dialog(GtkWidget *dialog)
{
    GtkWindow *window = GTK_WINDOW(dialog);
    gtk_window_set_title(window, "Питание Miro");
    gtk_window_set_position(window, GTK_WIN_POS_CENTER);
    gtk_window_set_keep_above(window, TRUE);
    gtk_window_set_resizable(window, FALSE);
    gtk_window_set_default_size(window, 250, -1);
}

static int choose_action(void)
{
    GtkWidget *dialog = gtk_dialog_new_with_buttons("Питание Miro", NULL, GTK_DIALOG_MODAL,
                                                   "Отмена", GTK_RESPONSE_CANCEL, NULL);
    describe_dialog(dialog);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 8);
    gtk_box_set_spacing(GTK_BOX(box), 4);
    for (unsigned i = 0; i < G_N_ELEMENTS(actions); ++i) {
        GtkWidget *button = gtk_button_new_with_label(actions[i].label);
        gtk_widget_set_size_request(button, -1, 44);
        g_object_set_data(G_OBJECT(button), "response", GINT_TO_POINTER((int)i + 1));
        g_signal_connect(button, "clicked", G_CALLBACK(select_action), dialog);
        gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(dialog);
    int response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    return response > 0 ? response - 1 : -1;
}

static gboolean confirm_action(int action)
{
    GtkWidget *confirm = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                                GTK_BUTTONS_NONE, "%s", actions[action].question);
    describe_dialog(confirm);
    gtk_dialog_add_buttons(GTK_DIALOG(confirm), "Отмена", GTK_RESPONSE_CANCEL,
                           actions[action].label, GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(confirm), GTK_RESPONSE_CANCEL);
    int response = gtk_dialog_run(GTK_DIALOG(confirm));
    gtk_widget_destroy(confirm);
    return response == GTK_RESPONSE_ACCEPT;
}

static int run_action(int action)
{
    char *argv[] = {"/usr/bin/doas", "-n", "/usr/local/libexec/miro-request-reboot",
                    (char *)actions[action].mode, NULL};
    char *diagnostic = NULL;
    int status;
    GError *error = NULL;
    gboolean ok = g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL,
                               NULL, NULL, NULL, &diagnostic, &status, &error) &&
                  g_spawn_check_wait_status(status, &error);
    if (!ok) {
        GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR,
            GTK_BUTTONS_CLOSE, "Команда не выполнена");
        describe_dialog(dialog);
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s",
            diagnostic && *diagnostic ? g_strstrip(diagnostic) : error->message);
        gtk_dialog_run(GTK_DIALOG(dialog));
        gtk_widget_destroy(dialog);
        g_clear_error(&error);
    }
    g_free(diagnostic);
    return !ok;
}

int main(int argc, char **argv)
{
    int action = -1;
    if (argc > 2) return 2;
    if (argc == 2) {
        for (unsigned i = 0; i < G_N_ELEMENTS(actions); ++i)
            if (!strcmp(actions[i].mode, argv[1])) action = (int)i;
        if (action < 0) return 2;
    }
    if (!gtk_init_check(NULL, NULL)) return 1;
    char *path = g_build_filename(g_get_user_runtime_dir(), "miro-power-menu.lock", NULL);
    int lock = open(path, O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
    g_free(path);
    if (lock < 0) return 1;
    if (flock(lock, LOCK_EX | LOCK_NB) < 0) { close(lock); return 0; }
    if (action < 0) action = choose_action();
    int rc = action >= 0 && confirm_action(action) ? run_action(action) : 0;
    close(lock);
    return rc;
}
