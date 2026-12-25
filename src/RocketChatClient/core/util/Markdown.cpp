#include "Markdown.h"
#include <cmark-gfm.h>
#include <cmark-gfm-core-extensions.h>
#include <cmark-gfm-extension_api.h>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace
{
void Line(std::string& text)
{
    if (!text.empty() && text.back() != '\n')
        text.push_back('\n');
}

std::string Flatten(cmark_node* root)
{
    std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(root), cmark_iter_free);
    if (!iter)
        return {};
    std::string out;
    std::vector<int> lists;
    std::vector<size_t> links;
    for (;;)
    {
        const auto ev = cmark_iter_next(iter.get());
        if (ev == CMARK_EVENT_DONE)
            break;
        auto* n = cmark_iter_get_node(iter.get());
        const auto type = cmark_node_get_type(n);
        const std::string_view kind(cmark_node_get_type_string(n));
        const bool enter = ev == CMARK_EVENT_ENTER;
        if (out.size() > 96 * 1024)
            return {};
        if (kind == "table_cell")
        {
            if (enter && cmark_node_previous(n))
                out += "  │  ";
        }
        else if (kind == "table_row" || kind == "table_header")
            Line(out);
        else if (kind == "strikethrough")
            out += enter ? "〔已划除：" : "〕";
        else if (kind == "tasklist")
        {
            Line(out);
            if (enter)
                out += cmark_gfm_extensions_get_tasklist_item_checked(n) ? "☑ " : "☐ ";
        }
        else
            switch (type)
            {
            case CMARK_NODE_TEXT:
            case CMARK_NODE_CODE:
            case CMARK_NODE_HTML_INLINE:
            case CMARK_NODE_HTML_BLOCK:
            case CMARK_NODE_CODE_BLOCK:
            {
                const bool block = type == CMARK_NODE_CODE_BLOCK || type == CMARK_NODE_HTML_BLOCK;
                if (block)
                    Line(out);
                if (auto literal = cmark_node_get_literal(n))
                    out += literal;
                if (block)
                    Line(out);
                break;
            }
            case CMARK_NODE_LIST:
                Line(out);
                if (enter)
                    lists.push_back(
                        cmark_node_get_list_type(n) == CMARK_ORDERED_LIST ? cmark_node_get_list_start(n) : -1);
                else if (!lists.empty())
                    lists.pop_back();
                break;
            case CMARK_NODE_ITEM:
                Line(out);
                if (enter)
                {
                    if (lists.size() > 1 && lists.size() < 12)
                        out.append(2 * (lists.size() - 1), ' ');
                    if (lists.empty() || lists.back() < 0)
                        out += "• ";
                    else
                        out += std::to_string(lists.back()++) + ". ";
                }
                break;
            case CMARK_NODE_BLOCK_QUOTE:
                Line(out);
                if (enter)
                    out += "▎ ";
                break;
            case CMARK_NODE_THEMATIC_BREAK:
                Line(out);
                out += "──────\n";
                break;
            case CMARK_NODE_PARAGRAPH:
            case CMARK_NODE_HEADING:
                if (!enter)
                    Line(out);
                break;
            case CMARK_NODE_LINEBREAK:
            case CMARK_NODE_SOFTBREAK:
                out.push_back('\n');
                break;
            case CMARK_NODE_IMAGE:
            case CMARK_NODE_LINK:
                if (enter)
                {
                    if (type == CMARK_NODE_IMAGE)
                        out += "〔图片〕";
                    links.push_back(out.size());
                }
                else if (!links.empty())
                {
                    // Keep the actual target visible even if a link uses a misleading caption.
                    const auto start = links.back();
                    links.pop_back();
                    const char* url = cmark_node_get_url(n);
                    if (url && *url && out.compare(start, std::string::npos, url) != 0)
                    {
                        if (out.size() == start)
                            out += url;
                        else
                        {
                            out += " (";
                            out += url;
                            out += ')';
                        }
                    }
                }
                break;
            default:
                break;
            }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}
}

std::string MarkdownPreview(const std::string& source)
{
    // Skip normal chat and oversized payloads. No HTML renderer, URL handler or external fetch.
    if (source.empty() || source.size() > 24576 ||
        (source.find_first_of("*_~\x60[]#|>\n") == std::string::npos && source.rfind("- ", 0) != 0))
        return source;
    try
    {
        static std::once_flag init;
        std::call_once(init, cmark_gfm_core_extensions_ensure_registered);
        std::unique_ptr<cmark_parser, decltype(&cmark_parser_free)> parser(
            cmark_parser_new(CMARK_OPT_VALIDATE_UTF8 | CMARK_OPT_STRIKETHROUGH_DOUBLE_TILDE), cmark_parser_free);
        if (!parser)
            return source;
        for (auto name : {"table", "tasklist", "strikethrough"})
            if (auto* ext = cmark_find_syntax_extension(name))
                cmark_parser_attach_syntax_extension(parser.get(), ext);
        cmark_parser_feed(parser.get(), source.data(), source.size());
        std::unique_ptr<cmark_node, decltype(&cmark_node_free)> root(
            cmark_parser_finish(parser.get()), cmark_node_free);
        if (!root)
            return source;
        auto text = Flatten(root.get());
        if (!text.empty())
            return text;
    }
    catch (...)
    {
    }
    return source;
}
