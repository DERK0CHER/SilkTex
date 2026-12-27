/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "compiler.h"
#include "configfile.h"
#include "i18n.h"
#include <glib/gstdio.h>
#include <signal.h>
#include <unistd.h>

struct _SilktexCompiler {
    GObject parent_instance;

    char *typesetter;
    gboolean shell_escape;
    gboolean synctex;

    GThread *compile_thread;
    GMutex compile_mutex;
    GCond compile_cv;

    gboolean keep_running;
    gboolean paused;
    gboolean compile_requested;
    gboolean compiling;

    /* Copied from the editor on the main thread: the worker must never touch it. */
    char *pending_workfile;
    char *pending_source_dir;
    char *compile_log;
    int error_lines[BUFSIZ];

    GCancellable *cancellable; /* of the running compile */
};

G_DEFINE_FINAL_TYPE (SilktexCompiler, silktex_compiler, G_TYPE_OBJECT)

    enum { SIGNAL_COMPILE_STARTED, SIGNAL_COMPILE_FINISHED, SIGNAL_COMPILE_ERROR, N_SIGNALS };

static guint signals[N_SIGNALS];

static gboolean running_in_flatpak(void)
{
    return g_getenv("FLATPAK_ID") != NULL;
}

/* Own process group, so that a cancelled latexmk or shell script takes its children along. */
static void new_process_group(gpointer user_data)
{
    (void)user_data;
    setpgid(0, 0);
}

static void kill_process_group(GSubprocess *proc)
{
    const char *pid = g_subprocess_get_identifier(proc);
    if (pid != NULL) kill(-(pid_t)g_ascii_strtoll(pid, NULL, 10), SIGKILL);
    g_subprocess_wait(proc, NULL, NULL);
}

/* @input_dir: extra directory in which BibTeX and makeindex look for their input, or NULL. */
static gboolean spawn_tex_command(GCancellable *cancellable, const char *working_dir,
                                  const char *input_dir, GPtrArray *argv, char **stdout_buf,
                                  char **stderr_buf, int *exit_status, GError **error)
{
    const char *program = (argv && argv->len > 0) ? g_ptr_array_index(argv, 0) : NULL;
    const char *cwd = working_dir && *working_dir ? working_dir : NULL;

    /* TeX tools are resolved from PATH only; inside Flatpak that is the
     * org.freedesktop.Sdk.Extension.texlive extension mounted at /app/texlive.
     * Report a missing tool ourselves so the log says how to fix it. A program
     * given as a path is left to the spawn, which resolves it against cwd. */
    if (program != NULL && strchr(program, G_DIR_SEPARATOR) == NULL) {
        g_autofree char *found = g_find_program_in_path(program);
        if (found == NULL) {
            if (running_in_flatpak()) {
                g_set_error(error, G_SPAWN_ERROR, G_SPAWN_ERROR_NOENT,
                            _("%s not found. Install the TeX Live extension: flatpak install "
                              "flathub org.freedesktop.Sdk.Extension.texlive//25.08"),
                            program);
            } else {
                g_set_error(error, G_SPAWN_ERROR, G_SPAWN_ERROR_NOENT,
                            _("%s not found. Install a TeX distribution (TeX Live or MiKTeX) and "
                              "make sure it is on PATH."),
                            program);
            }
            return FALSE;
        }
    }

    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_NONE;
    if (stdout_buf) flags |= G_SUBPROCESS_FLAGS_STDOUT_PIPE;
    if (stderr_buf) flags |= G_SUBPROCESS_FLAGS_STDERR_PIPE;
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(flags);
    if (cwd) g_subprocess_launcher_set_cwd(launcher, cwd);
    g_subprocess_launcher_set_child_setup(launcher, new_process_group, NULL, NULL);
    if (input_dir != NULL) {
        const char *vars[] = {"BIBINPUTS", "BSTINPUTS", "INDEXSTYLE"};
        for (gsize i = 0; i < G_N_ELEMENTS(vars); i++) {
            /* An empty last element stands for the default search path. */
            const char *old = g_getenv(vars[i]);
            g_autofree char *value =
                g_strconcat(input_dir, G_SEARCHPATH_SEPARATOR_S, old ? old : "", NULL);
            g_subprocess_launcher_setenv(launcher, vars[i], value, TRUE);
        }
    }

    g_autoptr(GSubprocess) proc =
        g_subprocess_launcher_spawnv(launcher, (const gchar *const *)argv->pdata, error);
    if (proc == NULL) return FALSE;

    g_autoptr(GBytes) out_bytes = NULL;
    g_autoptr(GBytes) err_bytes = NULL;
    gboolean ok = g_subprocess_communicate(proc, NULL, cancellable, stdout_buf ? &out_bytes : NULL,
                                           stderr_buf ? &err_bytes : NULL, error);

    if (!ok) {
        kill_process_group(proc);
        return FALSE;
    }

    if (stdout_buf) {
        gsize len = 0;
        const char *data = out_bytes ? g_bytes_get_data(out_bytes, &len) : NULL;
        *stdout_buf = g_strndup(data ? data : "", len);
    }
    if (stderr_buf) {
        gsize len = 0;
        const char *data = err_bytes ? g_bytes_get_data(err_bytes, &len) : NULL;
        *stderr_buf = g_strndup(data ? data : "", len);
    }
    if (exit_status) *exit_status = g_subprocess_get_status(proc);
    return TRUE;
}

typedef struct {
    SilktexCompiler *self;
    char *log;
    gboolean success;
} CompileResult;

static void compile_result_free(gpointer data)
{
    CompileResult *res = data;
    g_object_unref(res->self);
    g_free(res->log);
    g_free(res);
}

/* Runs on the main thread. compile_log is only ever written here (and in
 * dispose), so silktex_compiler_get_log() callers never race the worker. */
static gboolean emit_compile_result(gpointer user_data)
{
    CompileResult *res = user_data;
    SilktexCompiler *self = res->self;

    /* Stopped meanwhile: whoever listens is being torn down. */
    if (!self->keep_running) return G_SOURCE_REMOVE;

    if (res->log != NULL) {
        g_free(self->compile_log);
        self->compile_log = g_steal_pointer(&res->log);
    }
    g_signal_emit(self, signals[res->success ? SIGNAL_COMPILE_FINISHED : SIGNAL_COMPILE_ERROR], 0);
    return G_SOURCE_REMOVE;
}

/* Only releases the result, on the main thread because it may hold the last compiler ref. */
static gboolean drop_compile_result(gpointer user_data)
{
    (void)user_data;
    return G_SOURCE_REMOVE;
}

/* TeX does not create directories: \include{chapters/a} needs <outdir>/chapters for its .aux. */
static void create_include_dirs(const char *workfile, const char *outdir)
{
    g_autofree char *tex = NULL;
    if (!g_file_get_contents(workfile, &tex, NULL, NULL)) return;

    g_autoptr(GRegex) regex = g_regex_new("\\\\include\\s*\\{\\s*([^{}]+)/[^{}/]+\\}",
                                          G_REGEX_DEFAULT, G_REGEX_MATCH_DEFAULT, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    for (g_regex_match(regex, tex, G_REGEX_MATCH_DEFAULT, &match); g_match_info_matches(match);
         g_match_info_next(match, NULL)) {
        g_autofree char *dir = g_match_info_fetch(match, 1);
        if (g_path_is_absolute(dir) || strstr(dir, "..") != NULL) continue;
        g_autofree char *path = g_build_filename(outdir, dir, NULL);
        g_mkdir_with_parents(path, 0700);
    }
}

/* Back up PDF/synctex before invoking the typesetter; restore on failure so
 * the preview always shows the last successfully rendered version. */
static gboolean run_typesetter(SilktexCompiler *self, GCancellable *cancellable,
                               const char *workfile, const char *outdir, const char *source_dir,
                               char **log_out)
{
    g_autofree char *stdout_buf = NULL;
    g_autofree char *stderr_buf = NULL;
    g_autofree char *typesetter = NULL;
    gboolean shell_escape, synctex;
    GError *error = NULL;
    int exit_status = 0;

    /* Snapshot settings under the lock: apply_config() may replace them mid-run. */
    g_mutex_lock(&self->compile_mutex);
    typesetter = g_strdup(self->typesetter);
    shell_escape = self->shell_escape;
    synctex = self->synctex;
    g_mutex_unlock(&self->compile_mutex);

    g_autofree char *basename = g_path_get_basename(workfile);
    char *dot = strrchr(basename, '.');
    if (dot) *dot = '\0';

    g_autofree char *final_pdf = g_strdup_printf("%s/%s.pdf", outdir, basename);
    g_autofree char *backup_pdf = g_strdup_printf("%s.lastgood", final_pdf);
    g_autofree char *final_synctex_gz = g_strdup_printf("%s/%s.synctex.gz", outdir, basename);
    g_autofree char *backup_synctex_gz = g_strdup_printf("%s.lastgood", final_synctex_gz);
    g_autofree char *final_synctex = g_strdup_printf("%s/%s.synctex", outdir, basename);
    g_autofree char *backup_synctex = g_strdup_printf("%s.lastgood", final_synctex);

    if (g_file_test(final_pdf, G_FILE_TEST_EXISTS)) {
        g_autoptr(GFile) src = g_file_new_for_path(final_pdf);
        g_autoptr(GFile) dst = g_file_new_for_path(backup_pdf);
        g_file_copy(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
    }
    if (g_file_test(final_synctex_gz, G_FILE_TEST_EXISTS)) {
        g_autoptr(GFile) src = g_file_new_for_path(final_synctex_gz);
        g_autoptr(GFile) dst = g_file_new_for_path(backup_synctex_gz);
        g_file_copy(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
    }
    if (g_file_test(final_synctex, G_FILE_TEST_EXISTS)) {
        g_autoptr(GFile) src = g_file_new_for_path(final_synctex);
        g_autoptr(GFile) dst = g_file_new_for_path(backup_synctex);
        g_file_copy(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
    }

    create_include_dirs(workfile, outdir);

    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(typesetter));
    /* latexmk produces DVI unless told otherwise. */
    if (g_str_has_suffix(typesetter, "latexmk")) g_ptr_array_add(argv, g_strdup("-pdf"));
    g_ptr_array_add(argv, g_strdup("-interaction=nonstopmode"));
    g_ptr_array_add(argv, g_strdup("-halt-on-error"));
    g_ptr_array_add(argv, g_strdup("-file-line-error"));
    if (shell_escape) g_ptr_array_add(argv, g_strdup("-shell-escape"));
    if (synctex) g_ptr_array_add(argv, g_strdup("-synctex=1"));
    g_ptr_array_add(argv, g_strdup_printf("-output-directory=%s", outdir));
    g_ptr_array_add(argv, g_strdup_printf("-jobname=%s", basename));
    g_ptr_array_add(argv, g_strdup(workfile));
    g_ptr_array_add(argv, NULL);

    gboolean result = spawn_tex_command(cancellable, source_dir, NULL, argv, &stdout_buf,
                                        &stderr_buf, &exit_status, &error);

    g_ptr_array_unref(argv);

    if (!result) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            g_warning("Failed to run typesetter: %s", error ? error->message : "unknown");
        *log_out = g_strdup_printf(_("Failed to run typesetter: %s\n"),
                                   error ? error->message : "unknown");
        g_clear_error(&error);
        if (g_file_test(backup_pdf, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) src = g_file_new_for_path(backup_pdf);
            g_autoptr(GFile) dst = g_file_new_for_path(final_pdf);
            g_file_move(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        } else {
            g_remove(final_pdf); /* a killed typesetter leaves a truncated file */
        }
        if (g_file_test(backup_synctex_gz, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) src = g_file_new_for_path(backup_synctex_gz);
            g_autoptr(GFile) dst = g_file_new_for_path(final_synctex_gz);
            g_file_move(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        }
        if (g_file_test(backup_synctex, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) src = g_file_new_for_path(backup_synctex);
            g_autoptr(GFile) dst = g_file_new_for_path(final_synctex);
            g_file_move(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        }
        return FALSE;
    }

    /* TeX logs may contain raw 8-bit bytes; GtkTextBuffer requires valid UTF-8. */
    const char *primary = (stdout_buf && *stdout_buf) ? stdout_buf : stderr_buf;
    *log_out = g_utf8_make_valid(primary ? primary : "", -1);

    gboolean success = (exit_status == 0);

    if (success) {
        g_remove(backup_pdf);
        g_remove(backup_synctex_gz);
        g_remove(backup_synctex);
    } else {
        /* Failed run may have truncated artifacts — restore last-good so
         * preview and SyncTeX mappings stay in sync. */
        if (g_file_test(backup_pdf, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) src = g_file_new_for_path(backup_pdf);
            g_autoptr(GFile) dst = g_file_new_for_path(final_pdf);
            g_file_move(src, dst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        }
        if (g_file_test(backup_synctex_gz, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) ssrc = g_file_new_for_path(backup_synctex_gz);
            g_autoptr(GFile) sdst = g_file_new_for_path(final_synctex_gz);
            g_file_move(ssrc, sdst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        }
        if (g_file_test(backup_synctex, G_FILE_TEST_EXISTS)) {
            g_autoptr(GFile) ssrc = g_file_new_for_path(backup_synctex);
            g_autoptr(GFile) sdst = g_file_new_for_path(final_synctex);
            g_file_move(ssrc, sdst, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, NULL);
        }
    }

    return success;
}

static gpointer compile_thread_func(gpointer data)
{
    SilktexCompiler *self = SILKTEX_COMPILER(data);

    while (TRUE) {
        g_mutex_lock(&self->compile_mutex);

        while ((!self->compile_requested || self->paused) && self->keep_running) {
            g_cond_wait(&self->compile_cv, &self->compile_mutex);
        }

        if (!self->keep_running) {
            g_mutex_unlock(&self->compile_mutex);
            break;
        }

        self->compile_requested = FALSE;
        self->compiling = TRUE;

        g_autofree char *workfile = g_steal_pointer(&self->pending_workfile);
        g_autofree char *source_dir = g_steal_pointer(&self->pending_source_dir);
        g_autoptr(GCancellable) cancellable = g_cancellable_new();
        self->cancellable = g_object_ref(cancellable);

        g_mutex_unlock(&self->compile_mutex);

        if (workfile != NULL) {
            g_autofree char *outdir = g_path_get_dirname(workfile);
            CompileResult *res = g_new0(CompileResult, 1);
            res->self = g_object_ref(self); /* keep alive until the idle has run */
            res->success =
                run_typesetter(self, cancellable, workfile, outdir, source_dir, &res->log);
            /* Nobody waits for a cancelled run or for a document closed meanwhile (the editor
             * removes its work directory); reporting it would blame the wrong document. */
            gboolean stale =
                g_cancellable_is_cancelled(cancellable) || !g_file_test(outdir, G_FILE_TEST_IS_DIR);
            g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                            stale ? drop_compile_result : emit_compile_result, res,
                            compile_result_free);
        }

        g_mutex_lock(&self->compile_mutex);
        g_clear_object(&self->cancellable);
        self->compiling = FALSE;
        g_mutex_unlock(&self->compile_mutex);
    }

    return NULL;
}

static void silktex_compiler_dispose(GObject *object)
{
    SilktexCompiler *self = SILKTEX_COMPILER(object);

    silktex_compiler_stop(self);

    g_clear_pointer(&self->typesetter, g_free);
    g_clear_pointer(&self->compile_log, g_free);
    g_clear_pointer(&self->pending_workfile, g_free);
    g_clear_pointer(&self->pending_source_dir, g_free);

    G_OBJECT_CLASS(silktex_compiler_parent_class)->dispose(object);
}

static void silktex_compiler_finalize(GObject *object)
{
    SilktexCompiler *self = SILKTEX_COMPILER(object);

    g_mutex_clear(&self->compile_mutex);
    g_cond_clear(&self->compile_cv);

    G_OBJECT_CLASS(silktex_compiler_parent_class)->finalize(object);
}

static void silktex_compiler_class_init(SilktexCompilerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = silktex_compiler_dispose;
    object_class->finalize = silktex_compiler_finalize;

    signals[SIGNAL_COMPILE_STARTED] =
        g_signal_new("compile-started", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                     NULL, G_TYPE_NONE, 0);

    signals[SIGNAL_COMPILE_FINISHED] =
        g_signal_new("compile-finished", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                     NULL, G_TYPE_NONE, 0);

    signals[SIGNAL_COMPILE_ERROR] =
        g_signal_new("compile-error", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                     NULL, G_TYPE_NONE, 0);
}

static void silktex_compiler_init(SilktexCompiler *self)
{
    g_mutex_init(&self->compile_mutex);
    g_cond_init(&self->compile_cv);

    self->typesetter = g_strdup("pdflatex");
    self->shell_escape = FALSE;
    self->synctex = TRUE;
    self->keep_running = FALSE;
    self->paused = FALSE;
    self->compiling = FALSE;
    self->compile_requested = FALSE;
}

SilktexCompiler *silktex_compiler_new(void)
{
    return g_object_new(SILKTEX_TYPE_COMPILER, NULL);
}

void silktex_compiler_set_typesetter(SilktexCompiler *self, const char *typesetter)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    g_free(self->typesetter);
    self->typesetter = g_strdup(typesetter);
    g_mutex_unlock(&self->compile_mutex);
}

const char *silktex_compiler_get_typesetter(SilktexCompiler *self)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), NULL);
    return self->typesetter;
}

void silktex_compiler_start(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    if (self->compile_thread != NULL) {
        g_mutex_unlock(&self->compile_mutex);
        return;
    }

    self->keep_running = TRUE;
    self->compile_thread = g_thread_new("silktex-compiler", compile_thread_func, self);
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_stop(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    if (self->compile_thread == NULL) {
        g_mutex_unlock(&self->compile_mutex);
        return;
    }

    self->keep_running = FALSE;
    if (self->cancellable != NULL) g_cancellable_cancel(self->cancellable);
    g_cond_signal(&self->compile_cv);
    g_mutex_unlock(&self->compile_mutex);

    g_thread_join(self->compile_thread);

    g_mutex_lock(&self->compile_mutex);
    self->compile_thread = NULL;
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_pause(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    self->paused = TRUE;
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_resume(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    self->paused = FALSE;
    g_cond_signal(&self->compile_cv);
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_request_compile(SilktexCompiler *self, SilktexEditor *editor)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));
    g_return_if_fail(editor == NULL || SILKTEX_IS_EDITOR(editor));

    g_mutex_lock(&self->compile_mutex);
    g_free(self->pending_workfile);
    g_free(self->pending_source_dir);
    self->pending_workfile = editor ? g_strdup(silktex_editor_get_workfile(editor)) : NULL;
    self->pending_source_dir = editor ? silktex_editor_get_source_dir(editor) : NULL;
    self->compile_requested = TRUE;
    g_cond_signal(&self->compile_cv);
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_force_compile(SilktexCompiler *self, SilktexEditor *editor)
{
    /* Asked for explicitly: do not queue behind a run that may never end (e.g. a TeX loop). */
    silktex_compiler_cancel(self);
    silktex_compiler_request_compile(self, editor);
}

void silktex_compiler_cancel(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));

    g_mutex_lock(&self->compile_mutex);
    if (self->cancellable != NULL) g_cancellable_cancel(self->cancellable);
    g_mutex_unlock(&self->compile_mutex);
}

gboolean silktex_compiler_is_running(SilktexCompiler *self)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), FALSE);
    return self->compile_thread != NULL;
}

gboolean silktex_compiler_is_compiling(SilktexCompiler *self)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), FALSE);
    g_mutex_lock(&self->compile_mutex);
    gboolean compiling = self->compiling;
    g_mutex_unlock(&self->compile_mutex);
    return compiling;
}

void silktex_compiler_set_shell_escape(SilktexCompiler *self, gboolean enabled)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));
    g_mutex_lock(&self->compile_mutex);
    self->shell_escape = enabled;
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_set_synctex(SilktexCompiler *self, gboolean enabled)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));
    g_mutex_lock(&self->compile_mutex);
    self->synctex = enabled;
    g_mutex_unlock(&self->compile_mutex);
}

void silktex_compiler_apply_config(SilktexCompiler *self)
{
    g_return_if_fail(SILKTEX_IS_COMPILER(self));
    const char *ts = config_get_string("Compile", "typesetter");
    if (ts && *ts) silktex_compiler_set_typesetter(self, ts);
    silktex_compiler_set_shell_escape(self, config_get_boolean("Compile", "shellescape"));
    silktex_compiler_set_synctex(self, config_get_boolean("Compile", "synctex"));
}

const char *silktex_compiler_get_log(SilktexCompiler *self)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), NULL);
    return self->compile_log;
}

int *silktex_compiler_get_error_lines(SilktexCompiler *self)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), NULL);
    return self->error_lines;
}

/* Run bibtex or makeindex on the files of the last compile, blocking briefly. The tool's output
 * replaces the compile log, so that a failure can be looked up there. */
static gboolean run_aux_tool(SilktexCompiler *self, SilktexEditor *editor, const char *tool,
                             const char *extension)
{
    const char *workfile = silktex_editor_get_workfile(editor);
    if (workfile == NULL) return FALSE;

    g_autofree char *basename = g_path_get_basename(workfile);
    g_autofree char *dirname = g_path_get_dirname(workfile);
    g_autofree char *source_dir = silktex_editor_get_source_dir(editor);

    char *dot = strrchr(basename, '.');
    if (dot) *dot = '\0';

    /* Relative to the working directory: with openout_any=p, makeindex refuses absolute paths. */
    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(tool));
    g_ptr_array_add(argv, g_strconcat(basename, extension, NULL));
    g_ptr_array_add(argv, NULL);

    g_autofree char *out = NULL;
    g_autofree char *err = NULL;
    g_autoptr(GError) error = NULL;
    int exit_status = 0;
    gboolean result =
        spawn_tex_command(NULL, dirname, source_dir, argv, &out, &err, &exit_status, &error);
    g_ptr_array_unref(argv);

    g_autofree char *log = result ? g_strconcat(out, err, NULL) : g_strdup(error->message);
    g_free(self->compile_log);
    self->compile_log = g_utf8_make_valid(log, -1);

    return result && exit_status == 0;
}

gboolean silktex_compiler_run_makeindex(SilktexCompiler *self, SilktexEditor *editor)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), FALSE);
    g_return_val_if_fail(SILKTEX_IS_EDITOR(editor), FALSE);
    return run_aux_tool(self, editor, "makeindex", ".idx");
}

gboolean silktex_compiler_run_bibtex(SilktexCompiler *self, SilktexEditor *editor)
{
    g_return_val_if_fail(SILKTEX_IS_COMPILER(self), FALSE);
    g_return_val_if_fail(SILKTEX_IS_EDITOR(editor), FALSE);
    return run_aux_tool(self, editor, "bibtex", "");
}
