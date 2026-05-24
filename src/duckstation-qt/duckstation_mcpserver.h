// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

class MainWindow;

/// Creates the MCP controller as a child of the main window (call once at startup).
void QtMcpServerInitialize(MainWindow* main_window);

/// (Re)starts or stops the TCP listener from current g_settings (call on UI thread).
void QtMcpServerSyncFromSettings();

/// True if any MCP client is connected (used to tighten background polling like GDB).
bool QtMcpServerHasClients();
