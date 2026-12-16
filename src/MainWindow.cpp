#include "MainWindow.h"

#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QDesktopServices>
#include <QEvent>
#include <QEasingCurve>
#include <QFocusEvent>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPixmap>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QShortcut>
#include <QStackedLayout>
#include <QStatusBar>
#include <QString>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>
#include <QtConcurrent/QtConcurrentRun>
#include <cmath>
#include <cstdio>

// =================== HeroCell ===================

HeroCell::HeroCell(const QString& label, bool magenta, QWidget* parent)
    : QWidget(parent), magenta_(magenta) {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(20, 12, 20, 12);
    outer->setSpacing(2);

    labelText_ = new QLabel(label, this);
    labelText_->setObjectName("heroLabel");
    labelText_->setTextInteractionFlags(Qt::NoTextInteraction);
    labelText_->setFocusPolicy(Qt::NoFocus);
    outer->addWidget(labelText_);

    auto* stackHost = new QWidget(this);
    stack_ = new QStackedLayout(stackHost);
    stack_->setContentsMargins(0, 0, 0, 0);

    valueLabel_ = new QLabel("—", this);
    valueLabel_->setObjectName(magenta ? "heroValue" : "heroValueB");
    valueLabel_->setTextInteractionFlags(Qt::NoTextInteraction);
    valueLabel_->setFocusPolicy(Qt::NoFocus);
    valueLabel_->setCursor(Qt::IBeamCursor);

    valueEdit_ = new QLineEdit(this);
    valueEdit_->setObjectName(magenta ? "heroValueEdit" : "heroValueEditB");
    valueEdit_->setAlignment(Qt::AlignLeft);
    valueEdit_->installEventFilter(this);

    stack_->addWidget(valueLabel_);
    stack_->addWidget(valueEdit_);
    stack_->setCurrentWidget(valueLabel_);
    outer->addWidget(stackHost);

    setMinimumWidth(170);
}

void HeroCell::bind(Scanner* scanner, const std::string& name) {
    scanner_ = scanner;
    name_ = name;
    refresh();
}

void HeroCell::setLabel(const QString& text) {
    labelText_->setText(text);
}

void HeroCell::refresh() {
    if (stack_->currentWidget() == valueEdit_) return;  // don't clobber typing
    std::optional<VarValue> v;
    if (scanner_ && !name_.empty()) v = scanner_->value(name_);
    if (!v || (v->type != VarType::Number && v->type != VarType::Bool)) {
        valueLabel_->setText("—");
        return;
    }
    valueLabel_->setText(QString::fromStdString(Scanner::formatValue(*v)));
}

void HeroCell::mouseDoubleClickEvent(QMouseEvent* /*e*/) {
    if (!scanner_ || name_.empty()) return;
    enterEdit();
}

void HeroCell::enterEdit() {
    valueEdit_->setText(valueLabel_->text() == "—" ? "" : valueLabel_->text());
    stack_->setCurrentWidget(valueEdit_);
    valueEdit_->setFocus();
    valueEdit_->selectAll();
}

void HeroCell::commitEdit() {
    if (committing_ || stack_->currentWidget() != valueEdit_) return;
    committing_ = true;
    QString text = valueEdit_->text().trimmed();
    stack_->setCurrentWidget(valueLabel_);
    committing_ = false;
    if (text.isEmpty() || !scanner_ || name_.empty()) {
        refresh();
        return;
    }
    emit editRequested(QString::fromStdString(name_), text);
    refresh();
}

void HeroCell::cancelEdit() {
    stack_->setCurrentWidget(valueLabel_);
    refresh();
}

bool HeroCell::eventFilter(QObject* watched, QEvent* event) {
    if (watched == valueEdit_) {
        if (event->type() == QEvent::KeyPress) {
            auto* ke = static_cast<QKeyEvent*>(event);
            if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
                commitEdit();
                return true;
            }
            if (ke->key() == Qt::Key_Escape) {
                cancelEdit();
                return true;
            }
        }
        if (event->type() == QEvent::FocusOut) {
            commitEdit();
        }
    }
    return QWidget::eventFilter(watched, event);
}

// =================== MainWindow ===================

// QTableWidgetItem subclass that sorts by numeric value rather than string.
class NumericValueItem : public QTableWidgetItem {
public:
    explicit NumericValueItem(const QString& text) : QTableWidgetItem(text) {}
    bool operator<(const QTableWidgetItem& other) const override {
        bool ok1 = false, ok2 = false;
        double a = text().toDouble(&ok1);
        double b = other.text().toDouble(&ok2);
        if (ok1 && ok2) return a < b;
        return QTableWidgetItem::operator<(other);
    }
};

// Clickable QLabel — hand cursor on hover, opens URL on click. Q_OBJECT not
// needed (no signals/slots), so AUTOMOC doesn't have to process this file.
class ClickableLabel : public QLabel {
public:
    ClickableLabel(const QString& html, const QString& url, QWidget* parent = nullptr)
        : QLabel(html, parent), url_(url) {
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover, true);
        setMouseTracking(true);
        setTextFormat(Qt::RichText);
        setTextInteractionFlags(Qt::NoTextInteraction);
        setFocusPolicy(Qt::NoFocus);
    }
protected:
    void enterEvent(QEnterEvent* e) override {
        setCursor(Qt::PointingHandCursor);
        QLabel::enterEvent(e);
    }
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() == Qt::LeftButton) {
            QDesktopServices::openUrl(QUrl(url_));
        }
        QLabel::mousePressEvent(e);
    }
private:
    QString url_;
};

// ----- Sliding mode-toggle indicator -----
// Encapsulated in a function-style helper that wires up the animation.
static void wireModeToggleIndicator(QFrame* host, QPushButton* left, QPushButton* right,
                                    QFrame* indicator) {
    auto place = [host, left, right, indicator](QPushButton* target, bool animate) {
        const int margin = 3;
        QRect r = target->geometry();
        QRect target_rect(r.x() + margin, margin,
                          r.width() - 2 * margin, host->height() - 2 * margin);
        if (animate) {
            auto* anim = new QPropertyAnimation(indicator, "geometry");
            anim->setDuration(200);
            anim->setEasingCurve(QEasingCurve::OutCubic);
            anim->setStartValue(indicator->geometry());
            anim->setEndValue(target_rect);
            anim->start(QAbstractAnimation::DeleteWhenStopped);
        } else {
            indicator->setGeometry(target_rect);
        }
    };
    // Listen to `toggled`, not `clicked`, so the slider follows state changes
    // even when they happen programmatically (e.g. mode auto-detect after a
    // scan or `setChecked()` from code paths).
    QObject::connect(left,  &QPushButton::toggled, [=](bool checked){ if (checked) place(left, true); });
    QObject::connect(right, &QPushButton::toggled, [=](bool checked){ if (checked) place(right, true); });
    QTimer::singleShot(0, [=]{ place(left->isChecked() ? left : right, false); });
}

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle("WolknerProtocol");
    setWindowIcon(QIcon(":/icons/serge.png"));
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    resize(1100, 820);

    auto* central = new QWidget(this);
    central->setObjectName("rootCentral");
    central->setAttribute(Qt::WA_StyledBackground, true);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // ============== HEADER ==============
    headerFrame_ = new QFrame(this);
    headerFrame_->setObjectName("headerFrame");
    headerFrame_->installEventFilter(this);
    headerFrame_->setFixedHeight(78);
    auto* headerLayout = new QHBoxLayout(headerFrame_);
    headerLayout->setContentsMargins(20, 12, 12, 12);
    headerLayout->setSpacing(14);

    // Portrait
    auto* portrait = new QLabel(this);
    portrait->setObjectName("brandPortrait");
    QPixmap pm(":/icons/serge.png");
    if (!pm.isNull()) {
        portrait->setPixmap(pm.scaled(50, 50, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    portrait->setFixedSize(50, 50);
    portrait->setAlignment(Qt::AlignCenter);
    headerLayout->addWidget(portrait, 0, Qt::AlignVCenter);

    // Wordmark + subtitle (single label, two-color HTML span — joined word)
    auto* leftCol = new QVBoxLayout();
    leftCol->setSpacing(0);
    auto* wordmark = new QLabel(
        "<span style='color:#e6e8ec;'>Wolkner</span>"
        "<span style='color:#d4a960;'>Protocol</span>", this);
    wordmark->setObjectName("brandWordmark");
    wordmark->setTextFormat(Qt::RichText);
    wordmark->setTextInteractionFlags(Qt::NoTextInteraction);
    wordmark->setFocusPolicy(Qt::NoFocus);
    leftCol->addWidget(wordmark);

    auto* subtitle = new QLabel("Suzerain  ·  Live State Editor", this);
    subtitle->setObjectName("brandSubtitle");
    subtitle->setTextInteractionFlags(Qt::NoTextInteraction);
    subtitle->setFocusPolicy(Qt::NoFocus);
    leftCol->addWidget(subtitle);
    headerLayout->addLayout(leftCol);
    headerLayout->addStretch();

    // Sliding mode toggle (Sordland / Rizia)
    auto* modeHost = new QFrame(this);
    modeHost->setObjectName("modeToggleHost");
    modeHost->setFixedSize(220, 36);
    auto* modeIndicator = new QFrame(modeHost);
    modeIndicator->setObjectName("modeIndicator");
    modeIndicator->setAttribute(Qt::WA_TransparentForMouseEvents);
    sordlandBtn_ = new QPushButton("Sordland", modeHost);
    sordlandBtn_->setObjectName("modeBtnLeft");
    sordlandBtn_->setCheckable(true);
    sordlandBtn_->setChecked(true);
    sordlandBtn_->setCursor(Qt::PointingHandCursor);
    sordlandBtn_->setFocusPolicy(Qt::NoFocus);
    sordlandBtn_->setGeometry(0, 0, 110, 36);
    riziaBtn_ = new QPushButton("Rizia", modeHost);
    riziaBtn_->setObjectName("modeBtnRight");
    riziaBtn_->setCheckable(true);
    riziaBtn_->setCursor(Qt::PointingHandCursor);
    riziaBtn_->setFocusPolicy(Qt::NoFocus);
    riziaBtn_->setGeometry(110, 0, 110, 36);
    // Exclusive group → exactly one is :checked at any moment, no paint-cycle
    // window where both look active and the indicator falls between them.
    auto* modeGroup = new QButtonGroup(this);
    modeGroup->setExclusive(true);
    modeGroup->addButton(sordlandBtn_);
    modeGroup->addButton(riziaBtn_);
    sordlandBtn_->raise();
    riziaBtn_->raise();
    modeIndicator->lower();
    wireModeToggleIndicator(modeHost, sordlandBtn_, riziaBtn_, modeIndicator);
    headerLayout->addWidget(modeHost, 0, Qt::AlignVCenter);
    // A click pins the choice; until then the strip follows the campaign the
    // game is playing (detectCampaignMode).
    connect(sordlandBtn_, &QPushButton::clicked, this, [this]{ modePinned_ = true; onSetSordland(); });
    connect(riziaBtn_,    &QPushButton::clicked, this, [this]{ modePinned_ = true; onSetRizia(); });

    headerLayout->addSpacing(14);

    // Author — entire `~ by wleeaf ~` is one clickable rectangle, hand cursor on hover.
    auto* author = new ClickableLabel(
        "<span style='color:#6b7080;'>~&nbsp;&nbsp;by&nbsp;&nbsp;</span>"
        "<span style='color:#d4a960; font-weight:600;'>wleeaf</span>"
        "<span style='color:#6b7080;'>&nbsp;&nbsp;~</span>",
        "https://wleeaf.dev", this);
    author->setObjectName("brandAuthor");
    headerLayout->addWidget(author, 0, Qt::AlignVCenter);

    headerLayout->addSpacing(14);

    // Window controls
    minBtn_ = new QPushButton("─", this);
    minBtn_->setObjectName("winMinBtn");
    minBtn_->setFixedSize(34, 28);
    minBtn_->setCursor(Qt::PointingHandCursor);
    closeBtn_ = new QPushButton("✕", this);
    closeBtn_->setObjectName("winCloseBtn");
    closeBtn_->setFixedSize(34, 28);
    closeBtn_->setCursor(Qt::PointingHandCursor);
    headerLayout->addWidget(minBtn_, 0, Qt::AlignVCenter);
    headerLayout->addWidget(closeBtn_, 0, Qt::AlignVCenter);
    connect(minBtn_, &QPushButton::clicked, this, &MainWindow::showMinimized);
    connect(closeBtn_, &QPushButton::clicked, this, &MainWindow::close);

    layout->addWidget(headerFrame_);

    // ============== BODY (single padded area) ==============
    auto* body = new QWidget(this);
    body->setObjectName("bodyWrapper");
    body->setAttribute(Qt::WA_StyledBackground, true);
    auto* bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(24, 20, 24, 16);
    bodyLayout->setSpacing(16);

    // Hero card
    auto* heroCard = new QFrame(this);
    heroCard->setObjectName("heroCard");
    auto* heroLayout = new QHBoxLayout(heroCard);
    heroLayout->setContentsMargins(8, 12, 8, 12);
    heroLayout->setSpacing(0);

    heroSlot0_ = new HeroCell("BUDGET",    true,  this);
    heroSlot1_ = new HeroCell("WEALTH",    false, this);
    heroSlot2_ = new HeroCell("AUTHORITY", true,  this);
    heroSlot3_ = new HeroCell("ENERGY",    false, this);
    auto makeDivider = [&]() -> QLabel* {
        auto* d = new QLabel(this);
        d->setObjectName("heroDivider");
        d->setFixedWidth(1);
        return d;
    };
    heroLayout->addWidget(heroSlot0_);
    divBefore1_ = makeDivider();
    heroLayout->addWidget(divBefore1_);
    heroLayout->addWidget(heroSlot1_);
    divBefore2_ = makeDivider();
    heroLayout->addWidget(divBefore2_);
    heroLayout->addWidget(heroSlot2_);
    divBefore3_ = makeDivider();
    heroLayout->addWidget(divBefore3_);
    heroLayout->addWidget(heroSlot3_);
    heroLayout->addStretch();
    bodyLayout->addWidget(heroCard);

    for (auto* cell : { heroSlot0_, heroSlot1_, heroSlot2_, heroSlot3_ }) {
        connect(cell, &HeroCell::editRequested, this,
                [this](const QString& name, const QString& text) { writeVariable(name, text); });
    }

    // Toolbar
    auto* topBar = new QHBoxLayout();
    topBar->setSpacing(10);
    attachBtn_ = new QPushButton("Attach", this);
    attachBtn_->setObjectName("primaryButton");
    attachBtn_->setCursor(Qt::PointingHandCursor);
    refreshBtn_ = new QPushButton("Refresh", this);
    refreshBtn_->setObjectName("secondaryButton");
    refreshBtn_->setEnabled(false);
    refreshBtn_->setCursor(Qt::PointingHandCursor);
    filter_ = new QLineEdit(this);
    filter_->setPlaceholderText("Search variables or values   (e.g. budget, opinion, =5, >10)");
    filter_->setEnabled(false);

    topBar->addWidget(attachBtn_);
    topBar->addWidget(refreshBtn_);
    topBar->addSpacing(8);
    topBar->addWidget(filter_, 1);
    bodyLayout->addLayout(topBar);

    // Body card containing the table
    auto* bodyCard = new QFrame(this);
    bodyCard->setObjectName("bodyCard");
    auto* bodyCardLayout = new QVBoxLayout(bodyCard);
    bodyCardLayout->setContentsMargins(0, 0, 0, 0);
    bodyCardLayout->setSpacing(0);
    table_ = new QTableWidget(this);
    table_->setColumnCount(2);
    table_->setHorizontalHeaderLabels({"Variable", "Value"});
    table_->horizontalHeader()->setStretchLastSection(false);
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    table_->setColumnWidth(1, 180);
    table_->verticalHeader()->setVisible(false);
    table_->setAlternatingRowColors(true);
    table_->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSortingEnabled(false);  // we sort manually on header click
    table_->setShowGrid(false);
    table_->setFocusPolicy(Qt::ClickFocus);
    table_->verticalHeader()->setDefaultSectionSize(32);
    table_->horizontalHeader()->setFixedHeight(40);
    table_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table_->horizontalHeader()->setSortIndicatorShown(true);
    table_->horizontalHeader()->setSectionsClickable(true);

    // Manual-sort behaviour: sortingEnabled stays OFF so live polling never
    // rearranges rows. Clicking a header column sorts once, toggling
    // ascending/descending. Rows then hold position until the next click.
    connect(table_->horizontalHeader(), &QHeaderView::sectionClicked,
            this, [this](int col){
        auto* hdr = table_->horizontalHeader();
        Qt::SortOrder order = Qt::AscendingOrder;
        if (hdr->sortIndicatorSection() == col &&
            hdr->sortIndicatorOrder() == Qt::AscendingOrder) {
            order = Qt::DescendingOrder;
        }
        suppressCellEvent_ = true;
        table_->sortItems(col, order);
        suppressCellEvent_ = false;
        hdr->setSortIndicator(col, order);
    });

    bodyCardLayout->addWidget(table_);
    bodyLayout->addWidget(bodyCard, 1);

    layout->addWidget(body, 1);

    setCentralWidget(central);

    // Status bar
    statusLabel_ = new QLabel("◇  Not attached  ·  click Attach with Suzerain running", this);
    statusLabel_->setTextInteractionFlags(Qt::NoTextInteraction);
    statusLabel_->setFocusPolicy(Qt::NoFocus);
    statusLabel_->setObjectName("statusLabel");
    statusBar()->addWidget(statusLabel_, 1);
    statusBar()->setSizeGripEnabled(false);

    // === Live polling (1 Hz) ===
    // The Scanner re-checks its anchors and reads every value on a worker
    // thread; the table and the hero strip update when it's done, so the UI
    // never waits on the game's memory.
    auto* livePoll = new QTimer(this);
    livePoll->setInterval(1000);
    connect(livePoll, &QTimer::timeout, this, &MainWindow::pollAsync);
    livePoll->start();

    // === Window fade-in animation on launch ===
    auto* fadeFx = new QGraphicsOpacityEffect(central);
    fadeFx->setOpacity(0.0);
    central->setGraphicsEffect(fadeFx);
    auto* fadeAnim = new QPropertyAnimation(fadeFx, "opacity", this);
    fadeAnim->setDuration(280);
    fadeAnim->setStartValue(0.0);
    fadeAnim->setEndValue(1.0);
    fadeAnim->setEasingCurve(QEasingCurve::OutCubic);
    QTimer::singleShot(0, [fadeAnim, central]{
        fadeAnim->start(QAbstractAnimation::DeleteWhenStopped);
        // Detach the effect once the fade completes so it doesn't keep
        // rendering the whole tree through an offscreen buffer.
        QObject::connect(fadeAnim, &QPropertyAnimation::finished, [central]{
            central->setGraphicsEffect(nullptr);
        });
    });

    // Signals
    connect(attachBtn_, &QPushButton::clicked, this, &MainWindow::onAttachClicked);
    connect(refreshBtn_, &QPushButton::clicked, this, &MainWindow::onRefreshClicked);
    connect(filter_, &QLineEdit::textChanged, this, &MainWindow::onFilterChanged);
    connect(table_, &QTableWidget::cellChanged, this, &MainWindow::onCellChanged);
    connect(&scanWatcher_, &QFutureWatcher<bool>::finished, this, &MainWindow::onScanFinished);
    connect(&pollWatcher_, &QFutureWatcher<int>::finished, this, &MainWindow::onPollFinished);
}

MainWindow::~MainWindow() {
    scanWatcher_.waitForFinished();
    pollWatcher_.waitForFinished();
    delete scanner_;
}

void MainWindow::setStatus(const QString& msg) {
    statusLabel_->setText(msg);
}

static void startStatusPulse(QLabel* label, QObject* owner) {
    auto* pulseFx = new QGraphicsOpacityEffect(label);
    pulseFx->setOpacity(1.0);
    label->setGraphicsEffect(pulseFx);
    auto* pulse = new QPropertyAnimation(pulseFx, "opacity", owner);
    pulse->setDuration(1400);
    pulse->setKeyValueAt(0.0, 1.0);
    pulse->setKeyValueAt(0.5, 0.45);
    pulse->setKeyValueAt(1.0, 1.0);
    pulse->setLoopCount(-1);
    pulse->start(QAbstractAnimation::DeleteWhenStopped);
}

static void stopStatusPulse(QLabel* label) {
    // Deleting the effect stops (and deletes) the animation driving it.
    label->setGraphicsEffect(nullptr);
}

void MainWindow::onAttachClicked() {
    auto pid = ProcessMem::findPidByName("Suzerain.exe");
    if (!pid) {
        QMessageBox::warning(this, "Suzerain not found",
                             "Couldn't find a running Suzerain.exe process.\n"
                             "Launch the game through Steam first, then click Attach.");
        return;
    }
    if (!mem_.attach(*pid)) {
        QMessageBox::critical(this, "Attach failed",
                              QString("Could not open the memory of process %1 — %2\n\n"
                                      "On Linux, give the binary cap_sys_ptrace or run it with sudo.")
                                  .arg(*pid).arg(QString::fromStdString(mem_.lastError())));
        return;
    }
    setStatus(QString("◇  Connected to PID %1  ·  scanning memory…").arg(*pid));
    attachBtn_->setEnabled(false);
    delete scanner_;
    scanner_ = new Scanner(mem_, [this](const std::string& msg){
        QMetaObject::invokeMethod(this, [this, msg](){
            setStatus(QString("◇  %1").arg(QString::fromStdString(msg)));
        }, Qt::QueuedConnection);
    });
    shownGeneration_ = 0;
    modePinned_ = false;
    runLocateAsync();
}

void MainWindow::runLocateAsync() {
    if (!scanner_ || scanWatcher_.isRunning()) return;
    startStatusPulse(statusLabel_, this);
    Scanner* s = scanner_;
    // Let a poll in flight finish first: both use the scanner.
    pollWatcher_.waitForFinished();
    scanWatcher_.setFuture(QtConcurrent::run([s]() { return s->locate(); }));
}

void MainWindow::onScanFinished() {
    stopStatusPulse(statusLabel_);
    bool ok = scanWatcher_.result();
    if (!ok) {
        bool alive = ProcessMem::findPidByName("Suzerain.exe").has_value();
        if (!alive) {
            mem_.detach();
            table_->setRowCount(0);
            valueItems_.clear();
            updateHeroStrip();
            attachBtn_->setEnabled(true);
            refreshBtn_->setEnabled(false);
            filter_->setEnabled(false);
            setStatus("◇  Suzerain closed  ·  click Attach when it runs again");
            return;
        }
        // Main menu, a loading screen, or the table was mid-rebuild: the
        // live poll keeps retrying.
        refreshBtn_->setEnabled(true);
        if (table_->rowCount() == 0) attachBtn_->setEnabled(true);
        setStatus("◇  No Lua variables found yet  ·  is the game past the main menu? Retrying…");
        return;
    }
    if (scanner_->generation() != shownGeneration_) populateTable();
    detectCampaignMode();
    updateHeroStrip();
    filter_->setEnabled(true);
    refreshBtn_->setEnabled(true);
    setStatus(QString("◆  Connected  ·  PID %1  ·  %2 variables  ·  double-click any value to edit")
                  .arg(mem_.pid()).arg(valueItems_.size()));
}

void MainWindow::pollAsync() {
    if (!mem_.isAttached() || !scanner_) return;
    if (scanWatcher_.isRunning() || pollWatcher_.isRunning()) return;
    if (!scanner_->located()) {
        // Lost earlier (or never found): look again, gently.
        static int backoff = 0;
        if (++backoff % 5 == 0) runLocateAsync();
        return;
    }
    Scanner* s = scanner_;
    pollWatcher_.setFuture(QtConcurrent::run([s]() { return (int)s->refresh(); }));
}

void MainWindow::onPollFinished() {
    if (!scanner_) return;
    auto health = (Scanner::Health)pollWatcher_.result();
    QString event = QString::fromStdString(scanner_->lastEvent());
    if (health == Scanner::Health::Lost) {
        setStatus(QString("◇  Lost track of the game's variables (%1)  ·  re-scanning…").arg(event));
        runLocateAsync();
        return;
    }
    if (health == Scanner::Health::Rebuilt && !event.isEmpty()) {
        lastEventShown_ = event;
        setStatus(QString("◆  Connected  ·  PID %1  ·  %2").arg(mem_.pid()).arg(event));
    }
    if (scanner_->generation() != shownGeneration_) populateTable();
    else applyValues();
    if (!modePinned_) detectCampaignMode();   // follows a newly loaded campaign
    for (auto* c : { heroSlot0_, heroSlot1_, heroSlot2_, heroSlot3_ })
        if (c->isVisible()) c->refresh();
}

// Writes the new values into the table's cells, leaving the one being edited alone.
void MainWindow::applyValues() {
    QTableWidgetItem* editing = nullptr;
    if (auto* fw = QApplication::focusWidget()) {
        if (qobject_cast<QLineEdit*>(fw)) {
            for (QWidget* p = fw->parentWidget(); p; p = p->parentWidget()) {
                if (p == table_->viewport() || p == table_) { editing = table_->currentItem(); break; }
            }
        }
    }
    auto names = scanner_->names();
    auto values = scanner_->values();
    suppressCellEvent_ = true;
    for (size_t i = 0; i < names.size() && i < values.size(); ++i) {
        auto it = valueItems_.find(names[i]);
        if (it == valueItems_.end() || it->second == editing) continue;
        QString shown = QString::fromStdString(Scanner::formatValue(values[i]));
        if (it->second->text() != shown) it->second->setText(shown);
    }
    suppressCellEvent_ = false;
}

bool MainWindow::writeVariable(const QString& name, const QString& text) {
    if (!scanner_) return false;
    std::string n = name.toStdString();
    auto cur = scanner_->value(n);
    if (!cur) {
        setStatus(QString("◇  %1 is no longer in the game's variables").arg(name));
        return false;
    }
    auto v = Scanner::parseValue(text.toStdString(), cur->type);
    if (!v) {
        QString kind = cur->type == VarType::Bool ? "true or false" : cur->type == VarType::Number ? "a number" : "text";
        QMessageBox::warning(this, "Invalid value", QString("%1 takes %2.").arg(name, kind));
        return false;
    }
    // A poll may be reading on the worker thread; write() waits for it, but
    // finish it first so its (older) values don't land after the write.
    pollWatcher_.waitForFinished();
    auto r = scanner_->write(n, *v);
    if (!r.ok) {
        QMessageBox::warning(this, "Write failed", QString("%1: %2").arg(name, QString::fromStdString(r.message)));
    } else {
        setStatus(QString("◆  Connected  ·  PID %1  ·  %2 = %3")
                      .arg(mem_.pid()).arg(name, QString::fromStdString(Scanner::formatValue(*v))));
    }
    applyValues();
    for (auto* c : { heroSlot0_, heroSlot1_, heroSlot2_, heroSlot3_ }) c->refresh();
    return r.ok;
}

void MainWindow::updateHeroStrip() {
    auto bindBy = [&](HeroCell* cell, const QString& label, const char* key) {
        cell->setLabel(label);
        bool live = mem_.isAttached() && scanner_ && key;
        cell->bind(live ? scanner_ : nullptr, key ? key : "");
    };

    if (mode_ == CampaignMode::Sordland) {
        // Layout:  [BUDGET]  |  [WEALTH]
        bindBy(heroSlot0_, "BUDGET", "BaseGame.GovernmentBudget");
        bindBy(heroSlot1_, "WEALTH", "BaseGame.PersonalWealth");
        bindBy(heroSlot2_, "",       nullptr);
        bindBy(heroSlot3_, "",       nullptr);
        heroSlot0_->setVisible(true);
        heroSlot1_->setVisible(true);
        heroSlot2_->setVisible(false);
        heroSlot3_->setVisible(false);
        divBefore1_->setVisible(true);
        divBefore2_->setVisible(false);
        divBefore3_->setVisible(false);
    } else {  // Rizia
        // Layout:  [AUTHORITY]  |  [BUDGET]  |  [ENERGY]
        // Authority and Budget swap positions (slot0 hosts Authority).
        bindBy(heroSlot0_, "AUTHORITY", "RiziaDLC.Resources_Authority");
        bindBy(heroSlot1_, "",          nullptr);
        bindBy(heroSlot2_, "BUDGET",    "RiziaDLC.Resources_Budget");
        bindBy(heroSlot3_, "ENERGY",    "RiziaDLC.Resources_Energy");
        heroSlot0_->setVisible(true);
        heroSlot1_->setVisible(false);
        heroSlot2_->setVisible(true);
        heroSlot3_->setVisible(true);
        divBefore1_->setVisible(false);
        divBefore2_->setVisible(true);
        divBefore3_->setVisible(true);
    }
}

void MainWindow::onSetSordland() {
    mode_ = CampaignMode::Sordland;
    sordlandBtn_->setChecked(true);
    riziaBtn_->setChecked(false);
    updateHeroStrip();
}

void MainWindow::onSetRizia() {
    mode_ = CampaignMode::Rizia;
    sordlandBtn_->setChecked(false);
    riziaBtn_->setChecked(true);
    updateHeroStrip();
}

// 4.0 keeps every campaign's variables in the one table, so the campaign is
// read from the story packs' progress flags: the one whose prologue is done (or
// whose turn counter has moved) and whose story isn't finished is being played.
// A Rizia game marks Sordland's story finished, as it follows on from it.
void MainWindow::detectCampaignMode() {
    if (modePinned_ || !scanner_) return;
    auto active = [this](const std::string& set) {
        auto num = [&](const char* k) { auto v = scanner_->value(set + k); return v ? v->number : 0.0; };
        bool started = num(".IsPrologueCompleted") != 0.0 || num(".CurrentTurn") > 1.0;
        return started && num(".IsStoryPackCompleted") == 0.0;
    };
    bool rizia = active("RiziaDLCSetup"), sordland = active("BaseGameSetup");
    CampaignMode want = mode_;
    if (rizia && !sordland) want = CampaignMode::Rizia;
    else if (sordland && !rizia) want = CampaignMode::Sordland;
    if (want == CampaignMode::Rizia && (mode_ != want || !riziaBtn_->isChecked())) onSetRizia();
    else if (want == CampaignMode::Sordland && (mode_ != want || !sordlandBtn_->isChecked())) onSetSordland();
}

void MainWindow::mousePressEvent(QMouseEvent* event) {
    QMainWindow::mousePressEvent(event);
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    // Header drag-to-move for the frameless window.
    if (watched == headerFrame_ && event->type() == QEvent::MouseButtonPress) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            // Don't drag if the click landed on a child widget (button, label link, etc.)
            QWidget* child = headerFrame_->childAt(me->pos());
            if (!child || child == headerFrame_) {
                if (auto* h = windowHandle()) {
                    h->startSystemMove();
                    return true;
                }
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::populateTable() {
    suppressCellEvent_ = true;
    shownGeneration_ = scanner_->generation();
    auto names = scanner_->names();
    auto values = scanner_->values();
    auto* hdr = table_->horizontalHeader();
    int sortCol = hdr->sortIndicatorSection();
    Qt::SortOrder sortOrder = hdr->sortIndicatorOrder();
    if (sortCol < 0 || sortCol > 1) { sortCol = 0; sortOrder = Qt::AscendingOrder; }

    table_->setSortingEnabled(false);
    table_->setUpdatesEnabled(false);
    table_->clearContents();
    table_->setRowCount((int)names.size());
    valueItems_.clear();
    valueItems_.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
        auto* nameItem = new QTableWidgetItem(QString::fromStdString(names[i]));
        nameItem->setFlags(nameItem->flags() & ~Qt::ItemIsEditable);
        auto* valItem = new NumericValueItem(QString::fromStdString(Scanner::formatValue(values[i])));
        if (values[i].type != VarType::Number && values[i].type != VarType::Bool && values[i].type != VarType::String)
            valItem->setFlags(valItem->flags() & ~Qt::ItemIsEditable);
        table_->setItem((int)i, 0, nameItem);
        table_->setItem((int)i, 1, valItem);
        valueItems_[names[i]] = valItem;
    }
    // Sort once; rows then hold their position until the user clicks a header.
    table_->sortItems(sortCol, sortOrder);
    hdr->setSortIndicator(sortCol, sortOrder);
    table_->setUpdatesEnabled(true);
    suppressCellEvent_ = false;
    applyFilter(filter_->text());
}

void MainWindow::onFilterChanged(const QString& text) {
    applyFilter(text);
}

// Filter syntax:
//   <text>           substring on name OR value (case-insensitive)
//   =<num>           value exactly equals num
//   !=<num>          value not equal
//   =<text>, !=<text> value is (not) exactly that text, e.g. =true
//   >, >=, <, <=     value comparison
void MainWindow::applyFilter(const QString& text) {
    QString raw = text.trimmed();
    QString lowered = raw.toLower();

    // Detect numeric comparator
    QString op;
    double opVal = 0.0;
    bool hasOp = false;
    QString opText;   // for =text / !=text
    auto tryOp = [&](const QString& sym) {
        if (raw.startsWith(sym)) {
            QString rest = raw.mid(sym.size()).trimmed();
            bool ok = false;
            double v = rest.toDouble(&ok);
            if (ok) { op = sym; opVal = v; hasOp = true; }
            else if ((sym == "=" || sym == "!=") && !rest.isEmpty()) { op = sym; opText = rest.toLower(); hasOp = true; ok = true; }
            return ok;
        }
        return false;
    };
    // Order matters: longer ops first
    tryOp(">=") || tryOp("<=") || tryOp("!=") || tryOp("=") || tryOp(">") || tryOp("<");

    int visible = 0;
    for (int r = 0; r < table_->rowCount(); ++r) {
        auto* nameItem = table_->item(r, 0);
        auto* valItem = table_->item(r, 1);
        if (!nameItem || !valItem) continue;

        bool show;
        if (raw.isEmpty()) {
            show = true;
        } else if (hasOp && !opText.isEmpty()) {
            bool same = valItem->text().toLower() == opText;
            show = op == "=" ? same : !same;
        } else if (hasOp) {
            bool ok = false;
            double v = valItem->text().toDouble(&ok);
            if (!ok) {
                show = false;
            } else if (op == "=")       show = (v == opVal);
            else if (op == "!=")        show = (v != opVal);
            else if (op == ">")         show = (v > opVal);
            else if (op == ">=")        show = (v >= opVal);
            else if (op == "<")         show = (v < opVal);
            else if (op == "<=")        show = (v <= opVal);
            else                         show = false;
        } else {
            show = nameItem->text().toLower().contains(lowered)
                || valItem->text().toLower().contains(lowered);
        }
        table_->setRowHidden(r, !show);
        if (show) visible++;
    }
    if (mem_.isAttached()) {
        setStatus(QString("◆  Connected  ·  PID %1  ·  %2 of %3 visible")
                      .arg(mem_.pid()).arg(visible).arg(valueItems_.size()));
    }
}


void MainWindow::onCellChanged(int row, int column) {
    if (suppressCellEvent_) return;
    if (column != 1) return;
    auto* nameItem = table_->item(row, 0);
    auto* valItem = table_->item(row, 1);
    if (!nameItem || !valItem) return;
    writeVariable(nameItem->text(), valItem->text());
}

void MainWindow::onRefreshClicked() {
    // Rarely needed: the live poll re-anchors by itself. This forces a full re-scan.
    refreshBtn_->setEnabled(false);
    setStatus("◇  Re-scanning memory…");
    runLocateAsync();
}
