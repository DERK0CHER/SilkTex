/*
 * SilkTex - Modern LaTeX Editor
 * Copyright (C) 2026 Bela Georg Barthelmes
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <locale.h>
#include <signal.h>

#include "application.h"

int main(int argc, char *argv[])
{
    setlocale(LC_ALL, "");
    /* Writing to a crashed silktex-node must fail with EPIPE, not kill the editor. */
    signal(SIGPIPE, SIG_IGN);

    g_autoptr(SilktexApplication) app = silktex_application_new();
    return g_application_run(G_APPLICATION(app), argc, argv);
}
