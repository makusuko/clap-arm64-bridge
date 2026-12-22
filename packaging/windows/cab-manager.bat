@echo off
rem SPDX-License-Identifier: LGPL-3.0-or-later
rem Run cab-manager (python zipapp) through the py launcher.
py -3 "%~dp0cab-manager.pyz" %*
