#pragma once

class QWidget;

namespace talq {

// What people may not send with TalQ, and how to report it. Shown inside the app, so it can be
// read without the web; CONTENT-RULES.md in the repository says the same.
void showContentRules(QWidget *parent);

} // namespace talq
