/* SPDX-License-Identifier: MIT */
#pragma once
enum pearl_sa_action { PEARL_SA_UNKNOWN = -1, PEARL_SA_PRESERVE = 0, PEARL_SA_REGISTER = 1 };
static enum pearl_sa_action pearl_sa_action(int proxy_present,
    int installed_known, int installed, int placeholder_known, int placeholder,
    int existing_bundle_valid)
{
    if (!proxy_present) return PEARL_SA_REGISTER;
    if (installed_known && installed && placeholder_known && !placeholder)
        return existing_bundle_valid ? PEARL_SA_PRESERVE : PEARL_SA_UNKNOWN;
    if ((installed_known && !installed) || (placeholder_known && placeholder))
        return PEARL_SA_REGISTER;
    return PEARL_SA_UNKNOWN;
}
