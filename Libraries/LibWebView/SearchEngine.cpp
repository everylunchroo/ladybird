/*
 * Copyright (c) 2023-2025, Tim Flynn <trflynn89@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Utf8View.h>
#include <LibURL/Parser.h>
#include <LibURL/URL.h>
#include <LibWebView/SearchEngine.h>

namespace WebView {

String SearchEngine::format_search_query_for_display(StringView query) const
{
    static constexpr auto MAX_SEARCH_STRING_LENGTH = 32;

    Utf8View query_view { query };
    auto is_truncated = query_view.length() > MAX_SEARCH_STRING_LENGTH;
    if (is_truncated)
        query_view = query_view.unicode_substring_view(0, MAX_SEARCH_STRING_LENGTH);

    return MUST(String::formatted("Search {} for “{}{}”", name, query_view.as_string(), is_truncated ? "…"sv : ""sv));
}

String SearchEngine::format_search_query_for_navigation(StringView query) const
{
    return MUST(query_url.replace("%s"sv, URL::percent_encode(query, URL::PercentEncodeSet::Component), ReplaceMode::All));
}

Optional<URL::URL> SearchEngine::suggestions_url_for_query(StringView query) const
{
    if (!suggestions_url.has_value())
        return {};
    return URL::Parser::basic_parse(MUST(suggestions_url->replace("%s"sv, URL::percent_encode(query, URL::PercentEncodeSet::Component), ReplaceMode::All)));
}

Optional<ResolvedSearchAlias> resolve_search_engine_alias(StringView input, ReadonlySpan<SearchEngine> available_search_engines)
{
    auto trimmed = input.trim_whitespace();
    if (!trimmed.starts_with('@'))
        return {};

    auto space = trimmed.find(' ');
    if (!space.has_value() || *space <= 1)
        return {};

    auto alias = trimmed.substring_view(1, *space - 1);
    auto query = trimmed.substring_view(*space + 1).trim_whitespace();
    if (query.is_empty())
        return {};

    for (auto const& engine : available_search_engines) {
        auto name = engine.name.bytes_as_string_view();
        if (name.equals_ignoring_ascii_case(alias))
            return ResolvedSearchAlias { engine, query };
        if (auto first_space = name.find(' '); first_space.has_value() && name.substring_view(0, *first_space).equals_ignoring_ascii_case(alias))
            return ResolvedSearchAlias { engine, query };
    }

    struct BuiltinAlias {
        StringView alias;
        StringView name;
        StringView query_url;
    };
    static constexpr BuiltinAlias builtin_aliases[] = {
        { "g"sv, "Google"sv, "https://www.google.com/search?q=%s"sv },
        { "google"sv, "Google"sv, "https://www.google.com/search?q=%s"sv },
        { "ddg"sv, "DuckDuckGo"sv, "https://duckduckgo.com/?q=%s"sv },
        { "duckduckgo"sv, "DuckDuckGo"sv, "https://duckduckgo.com/?q=%s"sv },
        { "bing"sv, "Bing"sv, "https://www.bing.com/search?q=%s"sv },
        { "brave"sv, "Brave"sv, "https://search.brave.com/search?q=%s"sv },
        { "kagi"sv, "Kagi"sv, "https://kagi.com/search?q=%s"sv },
        { "ecosia"sv, "Ecosia"sv, "https://ecosia.org/search?q=%s"sv },
        { "mojeek"sv, "Mojeek"sv, "https://www.mojeek.com/search?q=%s"sv },
        { "qwant"sv, "Qwant"sv, "https://www.qwant.com/?q=%s&t=web"sv },
        { "sp"sv, "Startpage"sv, "https://startpage.com/search?q=%s"sv },
        { "startpage"sv, "Startpage"sv, "https://startpage.com/search?q=%s"sv },
        { "yahoo"sv, "Yahoo"sv, "https://search.yahoo.com/search?p=%s"sv },
        { "yandex"sv, "Yandex"sv, "https://yandex.com/search/?text=%s"sv },
        { "yt"sv, "YouTube"sv, "https://www.youtube.com/results?search_query=%s"sv },
        { "youtube"sv, "YouTube"sv, "https://www.youtube.com/results?search_query=%s"sv },
        { "gh"sv, "GitHub"sv, "https://github.com/search?q=%s"sv },
        { "github"sv, "GitHub"sv, "https://github.com/search?q=%s"sv },
        { "w"sv, "Wikipedia"sv, "https://en.wikipedia.org/w/index.php?search=%s"sv },
        { "wiki"sv, "Wikipedia"sv, "https://en.wikipedia.org/w/index.php?search=%s"sv },
        { "wikipedia"sv, "Wikipedia"sv, "https://en.wikipedia.org/w/index.php?search=%s"sv },
        { "mdn"sv, "MDN Web Docs"sv, "https://developer.mozilla.org/en-US/search?q=%s"sv },
    };

    for (auto const& entry : builtin_aliases) {
        if (entry.alias.equals_ignoring_ascii_case(alias)) {
            return ResolvedSearchAlias {
                SearchEngine {
                    .name = MUST(String::from_utf8(entry.name)),
                    .query_url = MUST(String::from_utf8(entry.query_url)),
                    .suggestions_url = {},
                },
                query,
            };
        }
    }

    return {};
}

}
