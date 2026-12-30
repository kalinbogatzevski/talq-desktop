#pragma once

#include "BodyHtml.h"
#include "CodeScrollLogic.h"
#include "PainterTheme.h"

#include <QAbstractTextDocumentLayout>
#include <QRectF>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextFrame>
#include <QTextLayout>
#include <algorithm>
#include <memory>

namespace talq {

// Is this text block a fenced code block (a <pre>)?
//
// Qt gives a <pre> a block-level background from the style sheet's `pre` rule;
// inline <code> sets only a CHARACTER background and prose has none. These were
// each measured on Qt 6.10.1: nonBreakableLines used to be the marker but is
// false now that pre wraps (layOutCodeUnwrapped sets it again, on top-level
// blocks only, so it still cannot be the marker); BlockCodeFence / BlockCodeLanguage are never set by
// the HTML importer. The message HTML is colourless by contract, so the style
// sheet is the only thing that can put a fill on a block -- message content
// cannot fake a code block.
//
// A horizontal rule (<hr>, markdown "---") is the other block that carries a
// background brush -- it is how Qt takes the rule's colour from the style sheet
// -- and it is an empty block, not code: with no exclusion every "---" got a copy
// chip that copied nothing (found by counting these on a message with a rule).
inline bool isCodeBlock(const QTextBlock &b)
{
    if (!b.isValid())
        return false;
    const QTextBlockFormat f = b.blockFormat();
    return f.background().style() != Qt::NoBrush
        && !f.hasProperty(QTextFormat::BlockTrailingHorizontalRulerWidth);
}

// The text of one code block as a person would copy it: entities decoded, line
// breaks as '\n', indentation and tabs exactly as written. (One exception, by
// Qt: a no-break space U+00A0 comes out as a plain space.)
//
// QTextDocumentFragment::toPlainText, not QTextCursor::selectedText(): a code
// block is ONE text block whose lines are QChar::LineSeparator, and
// selectedText() keeps U+2028 for each of them -- pasted into a terminal or an
// editor that is junk. toPlainText maps them to '\n' (measured).
inline QString codeBlockPlainText(const QTextBlock &b)
{
    QTextCursor c(b);
    c.movePosition(QTextCursor::StartOfBlock);
    c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
    return c.selection().toPlainText();
}

// May this code block be laid out unwrapped and scrolled sideways? Only a block
// at the TOP level of the message. A block in a quote sits in a table cell, and
// Qt widens a cell to its widest unbreakable line, so the quote itself would grow
// past the bubble with nothing to clip it; a block in a list item or with an
// indent has its fill and its lines offset in ways the panel geometry below does
// not model. Those keep wrapping (white-space:pre-wrap), as every block did
// before.
inline bool codeBlockCanScroll(const QTextBlock &b)
{
    if (!isCodeBlock(b))
        return false;
    const QTextDocument *doc = b.document();
    if (!doc || doc->frameAt(b.position()) != doc->rootFrame() || b.textList())
        return false;
    const QTextBlockFormat f = b.blockFormat();
    return f.indent() == 0 && f.leftMargin() == 0.0 && f.textIndent() == 0.0;
}

// A code block's panel -- the painted fill, margin excluded -- in document
// coordinates, and whether it scrolls.
struct CodePanel {
    QRectF panel;            // for a block that scrolls, the VISIBLE part
    qreal  contentWidth = 0; // its widest line, from the panel's left edge (unwrapped blocks only)
    bool   scrolls = false;  // unwrapped and wider than the panel
};

// blockBoundingRect is the painted fill for a wrapped block (pixel-scanned), and
// its x is taken from the layout position, as the copy chip always did. An
// UNWRAPPED block is different: Qt sets an over-wide line's width to its natural
// width (QTextDocumentLayoutPrivate::layoutBlock), so its bounding rect is as
// wide as its widest line. Its panel is therefore cut back to where a wrapped
// block's fill ends -- the column minus the block's right margin, i.e. the copy
// chip's gutter -- and the rest of each line is what scrolls into view.
inline CodePanel codeBlockPanel(const QTextBlock &b)
{
    CodePanel out;
    const QTextDocument *doc = b.document();
    if (!doc || !b.isValid())
        return out;
    // blockBoundingRect lays the document out up to this block; the block's
    // QTextLayout is only complete after it.
    const QRectF br = doc->documentLayout()->blockBoundingRect(b);
    const QTextLayout *tl = b.layout();
    const qreal bx = tl ? tl->position().x() : br.x();
    out.panel = QRectF(bx, br.y(), br.width(), br.height());
    if (!tl || !b.blockFormat().nonBreakableLines())
        return out;

    for (int i = 0; i < tl->lineCount(); ++i) {
        const QTextLine ln = tl->lineAt(i);
        out.contentWidth = qMax(out.contentWidth, ln.x() + ln.naturalTextWidth());
    }
    const qreal visible = doc->textWidth() - b.blockFormat().rightMargin() - bx;
    if (visible > 0 && out.panel.width() > visible)
        out.panel.setWidth(visible);
    out.scrolls = codeScrollMax(out.contentWidth, out.panel.width()) > 0.0;
    return out;
}

// Lay every top-level code block out one source line per line, never wrapped.
//
// A wrapped code block stays inside its bubble but tears apart anything laid out
// in columns (an ASCII table, an mtr or ping summary, box drawing). So the block
// is made non-breaking -- QTextOption::ManualWrap: it breaks only at its own line
// separators -- and the chat clips a block wider than its panel to the panel and
// scrolls it sideways (CodeScrollLogic.h, ChatPainter). A block that fits lays
// out exactly as a wrapped one did: same lines, same fill, same idealWidth (line
// width + the gutter margin), so the bubble shrink-wraps to it as before.
//
// This is a per-block format and NOT the style sheet's job: `white-space:pre` on
// the `pre` rule would unwrap the code in quotes and lists too (see
// codeBlockCanScroll), and setDefaultTextOption would unwrap the prose.
//
// A block that scrolls needs room under it for its scrollbar
// (kCodeScrollStrip). Between blocks the <pre>'s 12px bottom margin holds it;
// but Qt adds no margin after the LAST block of a document, so when the message
// ends with such a block the document gets that much bottom margin -- through
// the root frame's format, the very thing setDocumentMargin sets.
inline void layOutCodeUnwrapped(QTextDocument &doc)
{
    bool any = false;
    for (QTextBlock b = doc.begin(); b.isValid(); b = b.next()) {
        if (!codeBlockCanScroll(b))
            continue;
        QTextBlockFormat noWrap;
        noWrap.setNonBreakableLines(true);
        QTextCursor cursor(b);
        cursor.mergeBlockFormat(noWrap);
        any = true;
    }
    if (!any)
        return;

    const QTextBlock last = doc.lastBlock();
    if (codeBlockCanScroll(last) && codeBlockPanel(last).scrolls) {
        QTextFrameFormat ff = doc.rootFrame()->frameFormat();
        if (ff.bottomMargin() < kCodeScrollStrip) {
            ff.setBottomMargin(kCodeScrollStrip);
            doc.rootFrame()->setFrameFormat(ff);
        }
    }
}

// Join the lines of a frame drawn with characters (┌ │ └), as bots send them.
//
// The vertical line of a font is as tall as that font's own line, and Inter's
// lines are taller than those of the fonts that have these characters
// (PainterTheme's interFont), so a frame fell apart into dashes. Text with such
// characters gets its lines 8 % closer, which closes the gap at 100 to 200 %
// screen scale. Code blocks are left alone: they are in one font throughout.
inline void joinFrameLines(QTextDocument &doc)
{
    for (QTextBlock b = doc.begin(); b.isValid(); b = b.next()) {
        const QString text = b.text();
        const bool frame = std::any_of(text.cbegin(), text.cend(), [](QChar c) {
            return c.unicode() >= 0x2500 && c.unicode() <= 0x257F;
        });
        if (!frame || isCodeBlock(b))
            continue;
        QTextBlockFormat closer;
        closer.setLineHeight(92, QTextBlockFormat::ProportionalHeight);
        QTextCursor(b).mergeBlockFormat(closer);
    }
}

// Build the QTextDocument a chat bubble paints its body from.
//
// This used to be a private static of LayoutEngine, which drags in the message
// model and the emoji tables -- so no test could call it, and the tests that
// wanted "what the chat shows" re-typed the recipe and quietly built a
// different document (one block per code LINE instead of the app's one block
// with line separators). A free, header-only function with a PainterTheme as
// its only dependency is what lets rich_text_contrast_test and the wrap/chip
// tests exercise the REAL thing.
inline std::shared_ptr<QTextDocument> createBodyDoc(
    const QString &html, qreal maxWidth, const PainterTheme &theme)
{
    auto doc = std::make_shared<QTextDocument>();
    doc->setDefaultFont(theme.bodyFont());
    doc->setTextWidth(maxWidth);
    doc->setDocumentMargin(0);

    // Theme colours for the formatted runs (<pre>, <code>, <a>, mentions).
    // The message HTML carries no colour of its own by contract (see
    // Message.cpp), so this is the only thing that inks them -- and it MUST
    // precede setHtml: Qt resolves the default style sheet while parsing, so
    // setting it afterwards silently does nothing. The same sheet is what makes
    // a <pre> wrap (white-space:pre-wrap, see PainterTheme::richTextStyleSheet)
    // -- a code block in a quote or a list; a top-level one is unwrapped below.
    doc->setDefaultStyleSheet(theme.richTextStyleSheet());

    // Stored text carries real newlines; see layoutHtml() for what the recipe
    // does and why it is one function.
    doc->setHtml(layoutHtml(html));

    // Top-level code keeps its columns: one source line per line, scrolled
    // sideways by the chat when it is wider than the bubble.
    layOutCodeUnwrapped(*doc);
    joinFrameLines(*doc);

    return doc;
}

} // namespace talq
