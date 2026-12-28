/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibTest/TestCase.h>
#include <LibWebView/Settings.h>
#include <UI/Qt/Theme.h>

#include <QColor>

namespace Theme = Ladybird::Theme;

// https://www.w3.org/TR/WCAG21/#dfn-relative-luminance
static float luminance(QColor const& color)
{
    auto linear = [](float channel) { return channel <= 0.04045f ? channel / 12.92f : AK::pow((channel + 0.055f) / 1.055f, 2.4f); };
    return (0.2126f * linear(color.redF())) + (0.7152f * linear(color.greenF())) + (0.0722f * linear(color.blueF()));
}

struct AppliedTheme {
    AppliedTheme(WebView::ThemePreference interface_theme, WebView::ColorTheme color_theme)
    {
        Theme::set_interface_theme(interface_theme);
        Theme::set_color_theme(color_theme);
    }

    ~AppliedTheme()
    {
        Theme::set_interface_theme(WebView::ThemePreference::System);
        Theme::set_color_theme(WebView::ColorTheme::Neutral);
    }
};

TEST_CASE(the_black_color_theme_makes_the_surfaces_of_the_dark_appearance_black)
{
    // NB: With increased contrast, the chrome stays neutral whatever the color theme.
    if (Theme::has_increased_contrast())
        return;
    AppliedTheme theme { WebView::ThemePreference::Dark, WebView::ColorTheme::Black };

    auto const& chrome = Theme::chrome();
    for (auto const& surface : { chrome.strip, chrome.toolbar, chrome.field_focused })
        EXPECT(surface == QColor(Qt::black));
    auto const& panel = Theme::panel();
    for (auto const& surface : { panel.surface, panel.page })
        EXPECT(surface == QColor(Qt::black));

    // The active tab and a panel have the fill of what is behind them, so an edge tells them from it.
    EXPECT(chrome.active_tab_edge.alpha() > 0);
    EXPECT(panel.edge.alpha() > 0);

    // https://www.w3.org/TR/WCAG21/#contrast-minimum
    for (auto const& ink : { chrome.text, chrome.muted, chrome.icon, panel.text, panel.body, panel.muted, panel.shortcut })
        EXPECT((luminance(ink) + 0.05f) / 0.05f >= 4.5f);
}

TEST_CASE(the_black_color_theme_leaves_the_light_appearance_as_the_neutral_theme_has_it)
{
    if (Theme::has_increased_contrast())
        return;
    QColor neutral_toolbar;
    QColor neutral_surface;
    {
        AppliedTheme theme { WebView::ThemePreference::Light, WebView::ColorTheme::Neutral };
        neutral_toolbar = Theme::chrome().toolbar;
        neutral_surface = Theme::panel().surface;
    }
    AppliedTheme theme { WebView::ThemePreference::Light, WebView::ColorTheme::Black };
    EXPECT(Theme::chrome().toolbar == neutral_toolbar);
    EXPECT(Theme::panel().surface == neutral_surface);
}
