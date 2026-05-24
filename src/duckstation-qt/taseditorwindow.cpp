// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "taseditorwindow.h"
#include "qthost.h"
#include "qtutils.h"

#include "core/host.h"
#include "core/system.h"
#include "core/tas_movie_file.h"
#include "core/tas_session.h"

#include "common/error.h"

#include "qtprogresscallback.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include <QtCore/QDir>
#include <QtCore/QEvent>
#include <QtCore/QPointer>
#include <QtCore/QSemaphore>
#include <QtCore/QSignalBlocker>
#include <QtCore/QTimer>
#include <QtGui/QAction>
#include <QtGui/QKeySequence>
#include <QtGui/QCloseEvent>
#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtCore/QItemSelectionModel>
#include <QtCore/QModelIndex>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFrame>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStyledItemDelegate>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QTableWidgetItem>
#include <QtWidgets/QToolBar>
#include <QtWidgets/QVBoxLayout>
#include <QtWidgets/QWidget>

// Matches `DigitalController::Button` / first 16 bits of `AnalogController::Button` (same order).
static constexpr int kBtnCount = 16;
static constexpr int ColFrame = 0;
static constexpr int ColP0Btn0 = 1;
static constexpr int ColP0LX = ColP0Btn0 + kBtnCount;
static constexpr int ColP0LY = ColP0LX + 1;
static constexpr int ColP0RX = ColP0LX + 2;
static constexpr int ColP0RY = ColP0LX + 3;
static constexpr int ColP1Btn0 = ColP0RY + 1;
static constexpr int ColP1LX = ColP1Btn0 + kBtnCount;
static constexpr int ColP1LY = ColP1LX + 1;
static constexpr int ColP1RX = ColP1LX + 2;
static constexpr int ColP1RY = ColP1LX + 3;
static constexpr int ColCount = ColP1RY + 1;

// TAStudio-style single glyphs (column position disambiguates e.g. L2 vs D-pad Left).
static constexpr const char* const kBtnGlyph[16] = {
  "s", "<", ">", "S", "U", "R", "D", "L", "L", "R", "l", "r", "T", "O", "X", "Q",
};

static bool IsButtonColumn(int col)
{
  return (col >= ColP0Btn0 && col < ColP0LX) || (col >= ColP1Btn0 && col < ColP1LX);
}

static int ButtonBitForColumn(int col)
{
  if (col >= ColP0Btn0 && col < ColP0LX)
    return col - ColP0Btn0;
  if (col >= ColP1Btn0 && col < ColP1LX)
    return col - ColP1Btn0;
  return -1;
}

static bool IsAnalogColumn(int col)
{
  return (col >= ColP0LX && col <= ColP0RY) || (col >= ColP1LX && col <= ColP1RY);
}

static void UnpackAnalog(u32 pack, u8* lx, u8* ly, u8* rx, u8* ry)
{
  *ly = static_cast<u8>((pack >> 24) & 0xFFu);
  *lx = static_cast<u8>((pack >> 16) & 0xFFu);
  *ry = static_cast<u8>((pack >> 8) & 0xFFu);
  *rx = static_cast<u8>(pack & 0xFFu);
}

static u32 PackAnalog(u8 lx, u8 ly, u8 rx, u8 ry)
{
  return (u32(ly) << 24) | (u32(lx) << 16) | (u32(ry) << 8) | u32(rx);
}

static void SetButtonCellDisplay(QTableWidgetItem* it, int bit_index, bool pressed)
{
  if (!it)
    return;
  it->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
  it->setTextAlignment(Qt::AlignCenter);
  it->setData(Qt::UserRole, pressed);
  it->setText(pressed ? QString::fromUtf8(kBtnGlyph[bit_index]) : QString());
}

static bool ReadButtonCellPressed(const QTableWidget* table, int row, int col)
{
  const QTableWidgetItem* it = table->item(row, col);
  if (!it)
    return false;
  if (it->data(Qt::UserRole).isValid())
    return it->data(Qt::UserRole).toBool();
  return !it->text().trimmed().isEmpty();
}

static QStringList BuildColumnLabels()
{
  QStringList h;
  h << QObject::tr("Frame");
  for (int i = 0; i < kBtnCount; i++)
    h << QString::fromUtf8(kBtnGlyph[i]);
  h << QObject::tr("lsX") << QObject::tr("lsY") << QObject::tr("rsX") << QObject::tr("rsY");
  for (int i = 0; i < kBtnCount; i++)
    h << QString::fromUtf8(kBtnGlyph[i]);
  h << QObject::tr("lsX") << QObject::tr("lsY") << QObject::tr("rsX") << QObject::tr("rsY");
  return h;
}

static bool TasFramesEqual(const TasFrame& lhs, const TasFrame& rhs)
{
  return (lhs.pad0_buttons == rhs.pad0_buttons && lhs.pad1_buttons == rhs.pad1_buttons &&
          lhs.pad0_analog == rhs.pad0_analog && lhs.pad1_analog == rhs.pad1_analog);
}

class TasAnalogSpinBoxDelegate final : public QStyledItemDelegate
{
public:
  explicit TasAnalogSpinBoxDelegate(QObject* parent = nullptr) : QStyledItemDelegate(parent) {}

  QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem& option,
                        const QModelIndex& index) const override
  {
    Q_UNUSED(option);
    Q_UNUSED(index);

    QSpinBox* sb = new QSpinBox(parent);
    sb->setFrame(false);
    sb->setRange(0, 255);
    sb->setWrapping(false);
    return sb;
  }

  void setEditorData(QWidget* editor, const QModelIndex& index) const override
  {
    QSpinBox* sb = qobject_cast<QSpinBox*>(editor);
    if (!sb)
      return;

    bool ok = false;
    const int value = index.data(Qt::EditRole).toString().trimmed().toInt(&ok);
    sb->setValue(ok ? std::clamp(value, 0, 255) : 128);
    sb->selectAll();
  }

  void setModelData(QWidget* editor, QAbstractItemModel* model, const QModelIndex& index) const override
  {
    QSpinBox* sb = qobject_cast<QSpinBox*>(editor);
    if (!sb || !model)
      return;

    sb->interpretText();
    model->setData(index, QString::number(sb->value()), Qt::EditRole);
  }

  void updateEditorGeometry(QWidget* editor, const QStyleOptionViewItem& option,
                            const QModelIndex& index) const override
  {
    Q_UNUSED(index);
    if (editor)
      editor->setGeometry(option.rect);
  }
};

class TasMovieTableWidget final : public QTableWidget
{
public:
  using CommitFn = std::function<void(std::vector<std::pair<u32, TasFrame>>)>;
  using BatchFn = std::function<void(bool)>;
  using AllowPaintFn = std::function<bool()>;
  using EnsureRowsFn = std::function<void(int)>;

  TasMovieTableWidget(QWidget* parent, CommitFn commit, BatchFn batch, AllowPaintFn allow_paint, EnsureRowsFn ensure_rows)
    : QTableWidget(parent), m_commit(std::move(commit)), m_batch(std::move(batch)),
      m_allow_button_paint(std::move(allow_paint)), m_ensure_rows(std::move(ensure_rows))
  {
  }

  bool isPaintingDrag() const { return m_drag_active; }
  bool isEditingCell() const { return state() == QAbstractItemView::EditingState; }

protected:
  bool event(QEvent* e) override;
  void mousePressEvent(QMouseEvent* e) override;
  void mouseMoveEvent(QMouseEvent* e) override;
  void mouseReleaseEvent(QMouseEvent* e) override;

private:
  std::optional<std::pair<int, int>> hitButtonCell(const QPoint& pos) const;
  void paintThroughRow(int end_row);
  void updateButtonCellVisual(int row, int col, bool pressed);
  void endPaintDrag(bool commit);

  CommitFn m_commit;
  BatchFn m_batch;
  AllowPaintFn m_allow_button_paint;
  EnsureRowsFn m_ensure_rows;
  bool m_drag_active = false;
  int m_anchor_col = -1;
  int m_anchor_row = -1;
  int m_last_paint_row = -1;
  bool m_stroke_pressed = false;
  std::set<int> m_dirty_rows;
};

std::optional<std::pair<int, int>> TasMovieTableWidget::hitButtonCell(const QPoint& pos) const
{
  const QModelIndex idx = indexAt(pos);
  if (!idx.isValid())
    return std::nullopt;
  const int c = idx.column();
  if (!IsButtonColumn(c))
    return std::nullopt;
  return std::make_pair(idx.row(), c);
}

void TasMovieTableWidget::updateButtonCellVisual(int row, int col, bool pressed)
{
  const int bit = ButtonBitForColumn(col);
  if (bit < 0)
    return;
  QTableWidgetItem* it = item(row, col);
  if (!it)
  {
    it = new QTableWidgetItem();
    setItem(row, col, it);
  }
  SetButtonCellDisplay(it, bit, pressed);
}

bool TasMovieTableWidget::event(QEvent* e)
{
  if (e->type() == QEvent::UngrabMouse && m_drag_active)
    endPaintDrag(false);
  return QTableWidget::event(e);
}

void TasMovieTableWidget::paintThroughRow(int end_row)
{
  if (m_anchor_col < 0 || end_row < 0)
    return;
  // Only extend the table to fit the painted row (not a large cushion). A big pre-grow makes a
  // single mistaken end_row paint hundreds of empty rows that then pick up the stroke on commit.
  if (m_ensure_rows && end_row >= (rowCount() - 1))
    m_ensure_rows(end_row);
  if (m_last_paint_row < 0)
    m_last_paint_row = m_anchor_row;
  const int r0 = std::min(m_last_paint_row, end_row);
  const int r1 = std::max(m_last_paint_row, end_row);
  for (int r = r0; r <= r1; r++)
  {
    updateButtonCellVisual(r, m_anchor_col, m_stroke_pressed);
    m_dirty_rows.insert(r);
  }
  m_last_paint_row = end_row;
}

void TasMovieTableWidget::endPaintDrag(bool commit)
{
  if (!m_drag_active)
    return;
  m_drag_active = false;
  m_last_paint_row = -1;
  m_batch(false);
  m_anchor_col = -1;
  m_anchor_row = -1;

  if (commit && !m_dirty_rows.empty() && m_commit)
  {
    std::vector<std::pair<u32, TasFrame>> batch;
    batch.reserve(m_dirty_rows.size());
    for (const int r : m_dirty_rows)
      batch.emplace_back(static_cast<u32>(r), TasEditorWindow::ReadFrameFromTableRow(this, r));
    m_dirty_rows.clear();
    m_commit(std::move(batch));
  }
  else
  {
    m_dirty_rows.clear();
  }
}

void TasMovieTableWidget::mousePressEvent(QMouseEvent* e)
{
  if (e->button() != Qt::LeftButton && e->button() != Qt::RightButton)
  {
    QTableWidget::mousePressEvent(e);
    return;
  }

  const auto hit = hitButtonCell(e->pos());
  if (!hit)
  {
    QTableWidget::mousePressEvent(e);
    return;
  }

  if (!m_allow_button_paint || !m_allow_button_paint())
  {
    QTableWidget::mousePressEvent(e);
    return;
  }

  m_drag_active = true;
  m_anchor_row = hit->first;
  m_anchor_col = hit->second;
  m_last_paint_row = m_anchor_row;
  m_dirty_rows.clear();
  m_batch(true);

  if (e->button() == Qt::RightButton)
    m_stroke_pressed = false;
  else
  {
    const bool cur = ReadButtonCellPressed(this, m_anchor_row, m_anchor_col);
    m_stroke_pressed = !cur;
  }
  updateButtonCellVisual(m_anchor_row, m_anchor_col, m_stroke_pressed);
  m_dirty_rows.insert(m_anchor_row);
}

void TasMovieTableWidget::mouseMoveEvent(QMouseEvent* e)
{
  if (m_drag_active && m_anchor_col >= 0)
  {
    // Use the same coordinate system as QTableView::indexAt (contents coordinates). Prefer any
    // cell under the cursor for the row: requiring the anchor column forced a rowAt() fallback
    // while dragging on the frame column, which does not use the same mapping and could jump the
    // stroke to the wrong row span (TAStudio-style "paint down" looked like hundreds of dupes).
    const QPoint p = e->position().toPoint();
    const QModelIndex idx = indexAt(p);
    if (idx.isValid())
      paintThroughRow(idx.row());
    else if (const int r = rowAt(p.y()); r >= 0)
      paintThroughRow(r);
    return;
  }
  QTableWidget::mouseMoveEvent(e);
}

void TasMovieTableWidget::mouseReleaseEvent(QMouseEvent* e)
{
  if ((e->button() == Qt::LeftButton || e->button() == Qt::RightButton) && m_drag_active)
  {
    endPaintDrag(true);
    return;
  }
  QTableWidget::mouseReleaseEvent(e);
}

TasFrame TasEditorWindow::ReadFrameFromTableRow(const QTableWidget* table, int row)
{
  TasFrame f{};
  if (!table || row < 0 || row >= table->rowCount())
    return f;

  auto read_pad_buttons = [table, row](int btn0_col) -> u16 {
    u16 bits = 0;
    for (int i = 0; i < kBtnCount; i++)
    {
      if (ReadButtonCellPressed(table, row, btn0_col + i))
        bits |= static_cast<u16>(1u << i);
    }
    return bits;
  };

  auto dec_u8 = [table, row](int col) -> u8 {
    QTableWidgetItem* it = table->item(row, col);
    if (!it)
      return 0x80;
    bool ok = false;
    const int v = it->text().trimmed().toInt(&ok);
    if (!ok)
      return 0x80;
    return static_cast<u8>(std::clamp(v, 0, 255));
  };

  f.pad0_buttons = read_pad_buttons(ColP0Btn0);
  f.pad1_buttons = read_pad_buttons(ColP1Btn0);
  f.pad0_analog = PackAnalog(dec_u8(ColP0LX), dec_u8(ColP0LY), dec_u8(ColP0RX), dec_u8(ColP0RY));
  f.pad1_analog = PackAnalog(dec_u8(ColP1LX), dec_u8(ColP1LY), dec_u8(ColP1RX), dec_u8(ColP1RY));
  return f;
}

void TasEditorWindow::WriteFrameToTableRow(QTableWidget* table, int row, const TasFrame& f,
                                           const bool lock_manual_movie_edits)
{
  if (!table || row < 0 || row >= table->rowCount())
    return;

  auto ensure = [table, row](int col) {
    if (!table->item(row, col))
      table->setItem(row, col, new QTableWidgetItem());
    return table->item(row, col);
  };

  const Qt::ItemFlags analog_flags = Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsEditable;
  const Qt::ItemFlags analog_flags_locked = Qt::ItemIsSelectable | Qt::ItemIsEnabled;
  const Qt::ItemFlags ro = Qt::ItemIsSelectable | Qt::ItemIsEnabled;

  ensure(ColFrame)->setText(QStringLiteral("%1").arg(row, 5, 10, QLatin1Char('0')));
  ensure(ColFrame)->setFlags(ro);
  ensure(ColFrame)->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);

  for (int i = 0; i < kBtnCount; i++)
  {
    QTableWidgetItem* it = ensure(ColP0Btn0 + i);
    const bool on = (f.pad0_buttons & (1u << i)) != 0;
    SetButtonCellDisplay(it, i, on);
  }

  u8 lx{}, ly{}, rx{}, ry{};
  UnpackAnalog(f.pad0_analog, &lx, &ly, &rx, &ry);
  ensure(ColP0LX)->setText(QString::number(lx));
  ensure(ColP0LY)->setText(QString::number(ly));
  ensure(ColP0RX)->setText(QString::number(rx));
  ensure(ColP0RY)->setText(QString::number(ry));
  for (int c = ColP0LX; c <= ColP0RY; c++)
    ensure(c)->setFlags(lock_manual_movie_edits ? analog_flags_locked : analog_flags);

  for (int i = 0; i < kBtnCount; i++)
  {
    QTableWidgetItem* it = ensure(ColP1Btn0 + i);
    const bool on = (f.pad1_buttons & (1u << i)) != 0;
    SetButtonCellDisplay(it, i, on);
  }

  UnpackAnalog(f.pad1_analog, &lx, &ly, &rx, &ry);
  ensure(ColP1LX)->setText(QString::number(lx));
  ensure(ColP1LY)->setText(QString::number(ly));
  ensure(ColP1RX)->setText(QString::number(rx));
  ensure(ColP1RY)->setText(QString::number(ry));
  for (int c = ColP1LX; c <= ColP1RY; c++)
    ensure(c)->setFlags(lock_manual_movie_edits ? analog_flags_locked : analog_flags);
}

void TasEditorWindow::flushPaintedRowsToCore(std::vector<std::pair<u32, TasFrame>> updates)
{
  if (updates.empty())
    return;

  EditCommand cmd;
  cmd.label = tr("Paint Input");
  cmd.rows.reserve(updates.size());
  u32 mn = std::numeric_limits<u32>::max();
  u32 mx = 0;
  for (const auto& p : updates)
  {
    mn = std::min(mn, p.first);
    mx = std::max(mx, p.first);

    RowEdit row_edit;
    row_edit.row = p.first;
    row_edit.after = p.second;
    row_edit.before =
      (p.first < m_cached_frames.size()) ? m_cached_frames[static_cast<size_t>(p.first)] : TasFrame{};
    if (!TasFramesEqual(row_edit.before, row_edit.after))
      cmd.rows.push_back(row_edit);
  }
  applyFrameUpdatesToCore(updates);
  for (const auto& [idx, fr] : updates)
    updateCachedFrame(idx, fr);

  pushEditCommand(std::move(cmd));
  noteInputEdits(mn, mx);
}

TasEditorWindow::TasEditorWindow(QWidget* parent)
  : QMainWindow(parent)
{
  setWindowTitle(tr("TAS Editor"));
  setAttribute(Qt::WA_DeleteOnClose, true);
  resize(1320, 620);

  QWidget* const central = new QWidget(this);
  auto* const root = new QHBoxLayout(central);
  root->setContentsMargins(4, 4, 4, 4);

  auto* const left = new QVBoxLayout();
  m_status = new QLabel(tr("TAS session"));

  m_table = new TasMovieTableWidget(
    central,
    [this](std::vector<std::pair<u32, TasFrame>> u) { flushPaintedRowsToCore(std::move(u)); },
    [this](bool b) { m_block_table_item_changed = b; },
    [this]() { return movieManualInputsAllowed(); },
    [this](int row) { ensureEditableTailRows(row); });
  m_table->setColumnCount(ColCount);
  m_table->setHorizontalHeaderLabels(BuildColumnLabels());
  m_table->horizontalHeader()->setStretchLastSection(false);
  m_table->horizontalHeader()->setMinimumSectionSize(22);
  for (int c = ColP0Btn0; c < ColP0LX; c++)
    m_table->setColumnWidth(c, 26);
  for (int c = ColP1Btn0; c < ColP1LX; c++)
    m_table->setColumnWidth(c, 26);
  auto* const analog_delegate = new TasAnalogSpinBoxDelegate(m_table);
  for (int c = ColP0LX; c <= ColP0RY; c++)
    m_table->setItemDelegateForColumn(c, analog_delegate);
  for (int c = ColP1LX; c <= ColP1RY; c++)
    m_table->setItemDelegateForColumn(c, analog_delegate);
  m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_table->setSelectionBehavior(QAbstractItemView::SelectItems);
  connect(m_table, &QTableWidget::itemChanged, this, &TasEditorWindow::onTableItemChanged);
  connect(m_table, &QTableWidget::cellDoubleClicked, this, &TasEditorWindow::onTableCellDoubleClicked);
  m_table->setContextMenuPolicy(Qt::NoContextMenu);
  m_table->installEventFilter(this);

  left->addWidget(m_status);
  left->addWidget(m_table, 1);

  auto* const sep = new QFrame();
  sep->setFrameShape(QFrame::VLine);
  sep->setFrameShadow(QFrame::Sunken);

  auto* const reel = new QVBoxLayout();
  reel->setSpacing(8);

  auto* const playback_group = new QGroupBox(tr("Playback"));
  auto* const playback_layout = new QVBoxLayout(playback_group);

  auto* const transport = new QHBoxLayout();
  m_btn_seek_start = new QPushButton();
  m_btn_seek_start->setToolTip(tr("Seek to start (frame 0)"));
  m_btn_seek_start->setIcon(style()->standardIcon(QStyle::SP_MediaSkipBackward));
  m_btn_frame_back = new QPushButton();
  m_btn_frame_back->setToolTip(tr("Seek to previous frame"));
  m_btn_frame_back->setIcon(style()->standardIcon(QStyle::SP_ArrowLeft));
  m_btn_play_pause = new QPushButton();
  m_btn_play_pause->setToolTip(tr("Pause or resume emulation"));
  m_btn_frame_advance = new QPushButton();
  m_btn_frame_advance->setToolTip(tr("Advance one frame (also requests unpause)"));
  m_btn_frame_advance->setIcon(style()->standardIcon(QStyle::SP_ArrowRight));
  transport->addWidget(m_btn_seek_start);
  transport->addWidget(m_btn_frame_back);
  transport->addWidget(m_btn_play_pause, 1);
  transport->addWidget(m_btn_frame_advance);
  connect(m_btn_seek_start, &QPushButton::clicked, this, &TasEditorWindow::seekEmulationStart);
  connect(m_btn_frame_back, &QPushButton::clicked, this, &TasEditorWindow::seekPreviousFrame);
  connect(m_btn_play_pause, &QPushButton::clicked, this, &TasEditorWindow::togglePlayPause);
  connect(m_btn_frame_advance, &QPushButton::clicked, this, &TasEditorWindow::frameAdvance);

  m_playback_cursor_label = new QLabel();
  m_playback_cursor_label->setWordWrap(true);
  m_playback_cursor_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
  m_playback_cursor_label->setToolTip(
    tr("Emulation frame is the core frame counter. \"Next movie input row\" is the piano-roll row the emulator will "
       "read on the next frame advance (TasSession playback index). After a seek or rebuild they should match; if "
       "not, use Seek or Rebuild."));
  playback_layout->addWidget(m_playback_cursor_label);

  auto* const bookmark_group = new QGroupBox(tr("Playback bookmark"));
  auto* const bookmark_layout = new QVBoxLayout(bookmark_group);
  auto* const bookmark_row = new QHBoxLayout();
  bookmark_row->addWidget(new QLabel(tr("Frame")));
  m_bookmark_frame_spin = new QSpinBox();
  m_bookmark_frame_spin->setMinimum(0);
  m_bookmark_frame_spin->setMaximum(99999999);
  m_bookmark_frame_spin->setMaximumWidth(120);
  m_bookmark_frame_spin->setToolTip(tr("When \"Seek on resume\" is on, unpausing runs Seek to this frame first (same "
                                       "as Go to frame — needs an anchor for past frame 0)."));
  m_bookmark_from_here_button = new QPushButton(tr("Set from current"));
  m_bookmark_from_here_button->setToolTip(tr("Sets the bookmark to the current emulation frame (shown above)."));
  connect(m_bookmark_from_here_button, &QPushButton::clicked, this, &TasEditorWindow::setBookmarkFromCurrentFrame);
  bookmark_row->addWidget(m_bookmark_frame_spin);
  bookmark_row->addWidget(m_bookmark_from_here_button);
  bookmark_row->addStretch(1);
  m_bookmark_seek_on_resume_checkbox = new QCheckBox(tr("Always seek to bookmark when resuming"));
  m_bookmark_seek_on_resume_checkbox->setToolTip(
    tr("When checked, pressing Play (unpause) seeks to the bookmark frame first, then runs. Unchecked: resume from "
       "the current frame."));
  bookmark_layout->addLayout(bookmark_row);
  bookmark_layout->addWidget(m_bookmark_seek_on_resume_checkbox);
  playback_layout->addWidget(bookmark_group);

  auto* const seek_row = new QHBoxLayout();
  seek_row->addWidget(new QLabel(tr("Go to frame")));
  m_seek_spin = new QSpinBox();
  m_seek_spin->setMinimum(0);
  m_seek_spin->setMaximum(99999999);
  m_seek_spin->setMaximumWidth(120);
  m_btn_seek_go = new QPushButton(tr("Seek"));
  seek_row->addWidget(m_seek_spin);
  seek_row->addWidget(m_btn_seek_go);
  connect(m_btn_seek_go, &QPushButton::clicked, this, &TasEditorWindow::seekToFrame);

  m_follow_playhead_checkbox = new QCheckBox(tr("Follow playhead"));
  m_follow_playhead_checkbox->setToolTip(tr("Keep the current frame row scrolled into view"));

  playback_layout->addLayout(transport);
  playback_layout->addLayout(seek_row);
  playback_layout->addWidget(m_follow_playhead_checkbox);

  m_rebuild_button = new QPushButton(tr("Rebuild to current…"));
  m_rebuild_button->setToolTip(
    tr("Replays inputs from the embedded anchor up to the current frame (and past any edited rows), like TAStudio "
       "greenzone invalidation."));
  connect(m_rebuild_button, &QPushButton::clicked, this, &TasEditorWindow::startReplayFromEditsInternal);
  playback_layout->addWidget(m_rebuild_button);

  m_auto_rebuild_checkbox = new QCheckBox(tr("Auto-rebuild after edit"));
  m_auto_rebuild_checkbox->setToolTip(
    tr("After painting or changing analog values, automatically replay from the anchor when possible."));
  playback_layout->addWidget(m_auto_rebuild_checkbox);

  m_auto_rebuild_debounce = new QTimer(this);
  m_auto_rebuild_debounce->setSingleShot(true);
  connect(m_auto_rebuild_debounce, &QTimer::timeout, this, [this]() {
    if (m_auto_rebuild_checkbox && m_auto_rebuild_checkbox->isChecked())
      startReplayFromEditsInternal();
  });

  auto* const input_group = new QGroupBox(tr("Input"));
  auto* const input_layout = new QVBoxLayout(input_group);
  m_record_checkbox = new QCheckBox(tr("Record (controller overwrites movie)"));
  m_record_checkbox->setToolTip(
    tr("BizHawk-style: when checked, your physical controllers overwrite the movie at the current frame each step. "
       "When unchecked, authored movie rows still play back, but running past the end of the movie appends live "
       "controller input so the reel keeps filling. You can also paint the piano roll (left click/drag to set, "
       "right click/drag to clear)."));
  m_record_checkbox->setChecked(false);
  connect(m_record_checkbox, &QCheckBox::toggled, this, [](bool on) {
    Host::RunOnCoreThread([on]() { TasSession::SetRecordEnabled(on); }, false);
  });
  input_layout->addWidget(m_record_checkbox);

  auto* const movie_group = new QGroupBox(tr("Movie"));
  auto* const movie_layout = new QVBoxLayout(movie_group);
  auto* const save_btn = new QPushButton(tr("Save Movie…"));
  auto* const load_btn = new QPushButton(tr("Open Movie…"));
  auto* const stop_btn = new QPushButton(tr("Stop TAS"));
  connect(save_btn, &QPushButton::clicked, this, &TasEditorWindow::saveMovie);
  connect(load_btn, &QPushButton::clicked, this, &TasEditorWindow::loadMovie);
  connect(stop_btn, &QPushButton::clicked, this, &TasEditorWindow::stopTas);
  movie_layout->addWidget(save_btn);
  movie_layout->addWidget(load_btn);
  movie_layout->addWidget(stop_btn);

  reel->addWidget(playback_group);
  reel->addWidget(input_group);
  reel->addWidget(movie_group);
  reel->addStretch(1);

  root->addLayout(left, 1);
  root->addWidget(sep);
  root->addLayout(reel);

  setCentralWidget(central);

  m_toolbar = addToolBar(tr("TAS"));
  m_toolbar->setMovable(false);
  m_undo_action = m_toolbar->addAction(tr("Undo"));
  m_redo_action = m_toolbar->addAction(tr("Redo"));
  m_undo_action->setShortcut(QKeySequence::Undo);
  m_redo_action->setShortcut(QKeySequence::Redo);
  addAction(m_undo_action);
  addAction(m_redo_action);
  QAction* const save_act = m_toolbar->addAction(tr("Save Movie…"));
  QAction* const load_act = m_toolbar->addAction(tr("Open Movie…"));
  QAction* const stop_act = m_toolbar->addAction(tr("Stop TAS"));
  connect(m_undo_action, &QAction::triggered, this, &TasEditorWindow::undoLastEdit);
  connect(m_redo_action, &QAction::triggered, this, &TasEditorWindow::redoLastEdit);
  connect(save_act, &QAction::triggered, this, &TasEditorWindow::saveMovie);
  connect(load_act, &QAction::triggered, this, &TasEditorWindow::loadMovie);
  connect(stop_act, &QAction::triggered, this, &TasEditorWindow::stopTas);
  updateUndoRedoActions();

  m_refresh_timer = std::make_unique<QTimer>(this);
  m_refresh_timer->setInterval(200);
  connect(m_refresh_timer.get(), &QTimer::timeout, this, &TasEditorWindow::refreshTable);
  m_refresh_timer->start();
  refreshTable();
}

TasEditorWindow::~TasEditorWindow() = default;

void TasEditorWindow::closeEvent(QCloseEvent* event)
{
  Host::RunOnCoreThread([]() { TasSession::Stop(); }, false);
  QMainWindow::closeEvent(event);
}

bool TasEditorWindow::eventFilter(QObject* watched, QEvent* event)
{
  if (watched == m_table && event->type() == QEvent::KeyPress)
  {
    const auto* const ke = static_cast<const QKeyEvent*>(event);
    if (ke->key() == Qt::Key_Delete || ke->key() == Qt::Key_Backspace)
    {
      if (clearSelectedRowsToNeutral())
        return true;
    }
  }

  return QMainWindow::eventFilter(watched, event);
}

bool TasEditorWindow::clearSelectedRowsToNeutral()
{
  if (!m_table || !movieManualInputsAllowed())
    return false;

  std::set<int> rows;
  if (QItemSelectionModel* const sm = m_table->selectionModel())
  {
    for (const QModelIndex& idx : sm->selectedIndexes())
      rows.insert(idx.row());
  }
  if (rows.empty())
  {
    const QModelIndex cur = m_table->currentIndex();
    if (cur.isValid())
      rows.insert(cur.row());
  }
  if (rows.empty())
    return false;

  const TasFrame neutral{};
  std::vector<std::pair<u32, TasFrame>> updates;
  EditCommand cmd;
  cmd.label = tr("Clear Input");
  u32 mn = std::numeric_limits<u32>::max();
  u32 mx = 0;

  for (const int r : rows)
  {
    if (r < 0 || r >= m_table->rowCount())
      continue;
    const u32 ur = static_cast<u32>(r);
    const TasFrame before = ReadFrameFromTableRow(m_table, r);
    if (TasFramesEqual(before, neutral))
      continue;

    mn = std::min(mn, ur);
    mx = std::max(mx, ur);

    RowEdit row_edit;
    row_edit.row = ur;
    row_edit.before = before;
    row_edit.after = neutral;
    cmd.rows.push_back(std::move(row_edit));
    updates.emplace_back(ur, neutral);
  }

  if (cmd.rows.empty())
    return false;

  const bool lock_movie_edits = (m_cached_mode == TasSession::Mode::Editing && m_cached_record_enabled);
  m_block_table_item_changed = true;
  for (const auto& p : updates)
    WriteFrameToTableRow(m_table, static_cast<int>(p.first), p.second, lock_movie_edits);
  m_block_table_item_changed = false;

  applyFrameUpdatesToCore(updates);
  for (const auto& [idx, fr] : updates)
    updateCachedFrame(idx, fr);

  pushEditCommand(std::move(cmd));
  noteInputEdits(mn, mx);
  return true;
}

void TasEditorWindow::applyPlayheadHighlight(int playhead_row, int row_count)
{
  auto clear_row = [this](int r) {
    if (r < 0 || r >= m_table->rowCount())
      return;
    for (int c = 0; c < ColCount; c++)
    {
      if (QTableWidgetItem* it = m_table->item(r, c))
        it->setBackground(QBrush());
    }
  };

  if (m_last_playhead_row >= 0 && m_last_playhead_row != playhead_row)
    clear_row(m_last_playhead_row);

  m_last_playhead_row = playhead_row;

  if (playhead_row >= 0 && playhead_row < row_count && playhead_row < m_table->rowCount())
  {
    const QColor hl(190, 225, 255);
    for (int c = 0; c < ColCount; c++)
    {
      if (QTableWidgetItem* it = m_table->item(playhead_row, c))
        it->setBackground(hl);
    }
  }
}

void TasEditorWindow::refreshTable()
{
  if (m_refresh_pending)
    return;

  if (!System::IsValid())
  {
    m_status->setText(tr("No active system."));
    if (m_playback_cursor_label)
      m_playback_cursor_label->setText(tr("No active system."));
    applyPlayheadHighlight(-1, 0);
    m_cached_mode = TasSession::Mode::Inactive;
    m_cached_record_enabled = false;
    m_last_emulation_frame = 0;
    m_cached_movie_size = 0;
    m_cached_movie_revision = 0;
    m_cached_frames.clear();
    if (m_table && m_table->rowCount() != 0)
      m_table->setRowCount(0);
    m_refresh_pending = false;
    return;
  }

  if (m_table->isPaintingDrag())
    return;

  if (m_table->isEditingCell())
    return;

  m_refresh_pending = true;
  QPointer<TasEditorWindow> wp(this);
  const u64 known_revision = m_cached_movie_revision;
  const u32 known_cached_size = m_cached_movie_size;
  const bool allow_tail_refresh = (m_edit_range_min == std::numeric_limits<u32>::max());
  const TasSession::Mode known_mode = m_cached_mode;
  const u64 refresh_generation = m_refresh_generation;
  Host::RunOnCoreThread(
    [wp, known_revision, known_cached_size, allow_tail_refresh, known_mode, refresh_generation]() {
      if (!wp)
        return;

      TasSession::Mode mode = TasSession::Mode::Inactive;
      size_t playback_index = 0;
      bool rec = false;
      u32 sys_frame = 0;
      bool paused = false;
      u32 movie_size = 0;
      u64 movie_revision = 0;
      std::vector<TasFrame> frames;
      bool frames_are_tail = false;
      u32 frame_start_index = 0;
      TasSession::GetEditorState(&mode, &playback_index, &rec, &movie_size, &movie_revision);
      sys_frame = System::GetFrameNumber();
      paused = System::IsPaused();
      const bool have_frames = (movie_revision != known_revision);
      if (have_frames)
      {
        const bool can_tail_refresh =
          (movie_size >= known_cached_size && known_cached_size > 0 && (movie_size - known_cached_size) <= 300u &&
           allow_tail_refresh && mode == known_mode);
        if (can_tail_refresh && movie_size > known_cached_size)
        {
          frames_are_tail = true;
          frame_start_index = known_cached_size;
          TasSession::CopyFramesFrom(frame_start_index, &frames);
        }
        else
        {
          TasSession::CopyFrames(&frames);
        }
      }

      Host::RunOnUIThread([wp, frames = std::move(frames), have_frames, frames_are_tail, frame_start_index, mode,
                           playback_index, rec, sys_frame, paused, movie_size, movie_revision,
                           refresh_generation]() mutable {
        if (!wp)
          return;
        wp->applyTableRefresh(std::move(frames), have_frames, frames_are_tail, frame_start_index, mode, playback_index,
                              rec, sys_frame, paused, movie_size, movie_revision, refresh_generation);
      });
    },
    false);
}

void TasEditorWindow::applyTableRefresh(std::vector<TasFrame> frames, const bool have_frames, const bool frames_are_tail,
                                        const u32 frame_start_index, const TasSession::Mode mode,
                                        const size_t playback_index, const bool rec, const u32 sys_frame,
                                        const bool paused, const u32 movie_size, const u64 movie_revision,
                                        const u64 refresh_generation)
{
  if (refresh_generation != m_refresh_generation)
    return;

  m_refresh_pending = false;
  m_cached_mode = mode;
  m_cached_record_enabled = rec;
  m_last_emulation_frame = sys_frame;
  m_cached_movie_size = movie_size;
  if (have_frames)
  {
    if (frames_are_tail)
    {
      if (m_cached_frames.size() < static_cast<size_t>(frame_start_index))
        m_cached_frames.resize(static_cast<size_t>(frame_start_index));
      m_cached_frames.insert(m_cached_frames.end(), frames.begin(), frames.end());
    }
    else
    {
      m_cached_frames = std::move(frames);
    }
    m_cached_movie_revision = movie_revision;
  }

  const int rows = static_cast<int>(m_cached_frames.size());
  const bool tas_on = (mode != TasSession::Mode::Inactive);
  if (m_rebuild_button)
    m_rebuild_button->setEnabled(tas_on && !m_rebuild_running);
  if (m_auto_rebuild_checkbox)
    m_auto_rebuild_checkbox->setEnabled(tas_on && !m_rebuild_running);

  const bool lock_movie = (mode == TasSession::Mode::Editing && rec);
  if (m_table)
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);

  const int displayed_rows = m_table ? m_table->rowCount() : 0;
  bool defer_tail_append = false;
  if (!paused && have_frames && frames_are_tail && displayed_rows >= 0 && m_last_table_lock_state == lock_movie)
  {
    const u32 unseen_rows = (rows > displayed_rows) ? static_cast<u32>(rows - displayed_rows) : 0u;
    const u32 batch_rows =
      (rows >= 20000) ? 256u : (rows >= 10000) ? 128u : (rows >= 4000) ? 64u : (rows >= 1500) ? 32u : 0u;
    defer_tail_append = (batch_rows > 0u && unseen_rows < batch_rows);
  }

  const bool need_table_rewrite =
    (have_frames && !defer_tail_append) || ((displayed_rows != rows) && !defer_tail_append) ||
    m_last_table_lock_state != lock_movie;
  const u32 rewrite_start_row =
    (have_frames && frames_are_tail && !defer_tail_append && m_last_table_lock_state == lock_movie) ? frame_start_index :
                                                                                                       0u;
  applyCachedFramesToTable(lock_movie, need_table_rewrite, rewrite_start_row);
  m_last_table_lock_state = lock_movie;

  const int highlight_rows = m_table ? m_table->rowCount() : rows;
  const int playhead_row = highlight_rows > 0 ? std::clamp(static_cast<int>(sys_frame), 0, highlight_rows - 1) : -1;
  applyPlayheadHighlight(playhead_row, highlight_rows);

  if (m_follow_playhead_checkbox && m_follow_playhead_checkbox->isChecked() && playhead_row >= 0 &&
      m_table->item(playhead_row, ColFrame) != nullptr)
  {
    m_table->scrollToItem(m_table->item(playhead_row, ColFrame), QAbstractItemView::PositionAtCenter);
  }

  if (m_btn_play_pause)
  {
    m_btn_play_pause->setIcon(style()->standardIcon(paused ? QStyle::SP_MediaPlay : QStyle::SP_MediaPause));
    m_btn_play_pause->setToolTip(paused ? tr("Resume emulation") : tr("Pause emulation"));
  }

  if (m_record_checkbox)
  {
    const QSignalBlocker b(*m_record_checkbox);
    m_record_checkbox->setChecked(rec);
  }

  updateRefreshInterval(paused, static_cast<u32>(rows));

  m_seek_spin->setMaximum(std::max(m_seek_spin->maximum(), std::max(rows, static_cast<int>(sys_frame)) + 1));

  QString pending;
  if (m_edit_range_min != std::numeric_limits<u32>::max())
    pending = tr(" — pending replay from frame %1").arg(m_edit_range_min);

  if (m_playback_cursor_label)
  {
    if (mode == TasSession::Mode::Editing)
    {
      const qulonglong next_row = static_cast<qulonglong>(playback_index);
      const qulonglong emu = static_cast<qulonglong>(sys_frame);
      const qint64 diff = static_cast<qint64>(playback_index) - static_cast<qint64>(sys_frame);
      QString sync_note;
      if (diff > 1 || diff < -1)
        sync_note = tr("\nNote: next input row and emulation frame differ by more than one — use Seek or Rebuild if "
                       "inputs look wrong.");

      m_playback_cursor_label->setText(
        tr("Playback cursor\n"
           "Emulation frame: %1\n"
           "Next movie input row: %2\n"
           "(piano row read on the next frame advance)%3")
          .arg(emu)
          .arg(next_row)
          .arg(sync_note));
    }
    else
    {
      m_playback_cursor_label->setText(tr("No active TAS session."));
    }
  }

  if (mode == TasSession::Mode::Editing)
  {
    m_status->setText(tr("TAS — %1 movie rows — paused: %2 — record %3%4")
                        .arg(rows)
                        .arg(paused ? tr("yes") : tr("no"))
                        .arg(rec ? tr("on") : tr("off"))
                        .arg(pending));
  }
  else
  {
    m_status->setText(tr("Inactive — %1 movie rows — frame %2 — paused: %3%4")
                        .arg(rows)
                        .arg(sys_frame)
                        .arg(paused ? tr("yes") : tr("no"))
                        .arg(pending));
  }
}

void TasEditorWindow::applyCachedFramesToTable(const bool lock_manual_movie_edits, const bool force_full_rewrite,
                                               const u32 start_row)
{
  if (!m_table)
    return;

  if (!force_full_rewrite)
    return;

  const int rows = static_cast<int>(m_cached_frames.size()) + 1;
  m_block_table_item_changed = true;
  if (m_table->rowCount() != rows)
    m_table->setRowCount(rows);

  const int start = std::clamp(static_cast<int>(start_row), 0, rows);
  for (int i = start; i < rows; i++)
  {
    const TasFrame frame =
      (static_cast<size_t>(i) < m_cached_frames.size()) ? m_cached_frames[static_cast<size_t>(i)] : TasFrame{};
    WriteFrameToTableRow(m_table, i, frame, lock_manual_movie_edits);
  }
  m_block_table_item_changed = false;
}

void TasEditorWindow::ensureEditableTailRows(const int inclusive_row)
{
  if (!m_table)
    return;

  const int desired_rows = std::max(inclusive_row + 2, static_cast<int>(m_cached_frames.size()) + 1);
  if (m_table->rowCount() >= desired_rows)
    return;

  const bool lock_manual_movie_edits = (m_cached_mode == TasSession::Mode::Editing && m_cached_record_enabled);
  const int old_rows = m_table->rowCount();
  m_block_table_item_changed = true;
  m_table->setRowCount(desired_rows);
  for (int i = old_rows; i < desired_rows; i++)
    WriteFrameToTableRow(m_table, i, TasFrame{}, lock_manual_movie_edits);
  m_block_table_item_changed = false;
}

void TasEditorWindow::updateRefreshInterval(const bool paused, const u32 rows)
{
  if (!m_refresh_timer)
    return;

  int interval = 200;
  if (!paused)
  {
    if (rows >= 20000)
      interval = 1200;
    else if (rows >= 10000)
      interval = 900;
    else if (rows >= 4000)
      interval = 700;
    else if (rows >= 1500)
      interval = 500;
    else if (rows >= 500)
      interval = 350;
    else
      interval = 250;
  }

  if (m_refresh_timer->interval() != interval)
    m_refresh_timer->setInterval(interval);
}

void TasEditorWindow::updateUndoRedoActions()
{
  if (m_undo_action)
  {
    m_undo_action->setEnabled(!m_undo_stack.empty());
    m_undo_action->setText(m_undo_stack.empty() ? tr("Undo") :
                                                   tr("Undo %1").arg(m_undo_stack.back().label));
  }
  if (m_redo_action)
  {
    m_redo_action->setEnabled(!m_redo_stack.empty());
    m_redo_action->setText(m_redo_stack.empty() ? tr("Redo") :
                                                   tr("Redo %1").arg(m_redo_stack.back().label));
  }
}

void TasEditorWindow::pushEditCommand(EditCommand cmd)
{
  if (m_history_replay_active || cmd.rows.empty())
    return;

  m_undo_stack.push_back(std::move(cmd));
  m_redo_stack.clear();
  updateUndoRedoActions();
}

void TasEditorWindow::updateCachedFrame(const u32 row, const TasFrame& frame)
{
  if (row >= m_cached_frames.size())
    m_cached_frames.resize(static_cast<size_t>(row) + 1u);
  m_cached_frames[static_cast<size_t>(row)] = frame;
  m_cached_movie_size = static_cast<u32>(m_cached_frames.size());
}

void TasEditorWindow::applyFrameUpdatesToCore(const std::vector<std::pair<u32, TasFrame>>& updates)
{
  if (updates.empty())
    return;

  Host::RunOnCoreThread(
    [u = updates]() {
      for (const auto& [idx, fr] : u)
        TasSession::SetMovieFrame(idx, fr);
    },
    false);
  m_cached_movie_revision += static_cast<u64>(updates.size());
}

void TasEditorWindow::applyHistoryCommand(const EditCommand& cmd, const bool use_after_frames)
{
  if (cmd.rows.empty())
    return;

  std::vector<std::pair<u32, TasFrame>> updates;
  updates.reserve(cmd.rows.size());
  u32 mn = std::numeric_limits<u32>::max();
  u32 mx = 0;
  for (const RowEdit& row : cmd.rows)
  {
    const TasFrame& frame = use_after_frames ? row.after : row.before;
    updates.emplace_back(row.row, frame);
    updateCachedFrame(row.row, frame);
    mn = std::min(mn, row.row);
    mx = std::max(mx, row.row);
  }

  m_history_replay_active = true;
  applyFrameUpdatesToCore(updates);
  applyCachedFramesToTable(m_cached_mode == TasSession::Mode::Editing && m_cached_record_enabled, true, 0);
  noteInputEdits(mn, mx);
  m_history_replay_active = false;
}

void TasEditorWindow::undoLastEdit()
{
  if (m_undo_stack.empty())
    return;

  EditCommand cmd = std::move(m_undo_stack.back());
  m_undo_stack.pop_back();
  applyHistoryCommand(cmd, false);
  m_redo_stack.push_back(std::move(cmd));
  updateUndoRedoActions();
}

void TasEditorWindow::redoLastEdit()
{
  if (m_redo_stack.empty())
    return;

  EditCommand cmd = std::move(m_redo_stack.back());
  m_redo_stack.pop_back();
  applyHistoryCommand(cmd, true);
  m_undo_stack.push_back(std::move(cmd));
  updateUndoRedoActions();
}

void TasEditorWindow::onTableItemChanged(QTableWidgetItem* item)
{
  if (m_block_table_item_changed || !item)
    return;
  if (item->column() == ColFrame)
    return;
  if (IsButtonColumn(item->column()))
    return;

  if (!movieManualInputsAllowed())
  {
    refreshTable();
    return;
  }

  const int row = item->row();
  const TasFrame f = ReadFrameFromTableRow(m_table, row);
  const TasFrame before = (static_cast<size_t>(row) < m_cached_frames.size()) ? m_cached_frames[static_cast<size_t>(row)] :
                                                                   TasFrame{};
  if (TasFramesEqual(before, f))
    return;

  applyFrameUpdatesToCore({std::make_pair(static_cast<u32>(row), f)});
  updateCachedFrame(static_cast<u32>(row), f);

  EditCommand cmd;
  cmd.label = tr("Edit Input");
  cmd.rows.push_back(RowEdit{static_cast<u32>(row), before, f});
  pushEditCommand(std::move(cmd));
  noteInputEdits(static_cast<u32>(row), static_cast<u32>(row));
}

void TasEditorWindow::seekToFrame(const bool resume_after_seek)
{
  if (!System::IsValid())
    return;

  const u32 target = static_cast<u32>(m_seek_spin->value());
  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread([wp, target, resume_after_seek]() {
    const bool was_paused = System::IsPaused();
    const bool should_resume_after_target = resume_after_seek || !was_paused;
    if (!was_paused && System::CanPauseSystem(true))
      System::PauseSystem(true);

    Error err;
    bool needs_run = false;
    const bool ok = TasSession::BeginSeekPlaybackToFrame(target, !should_resume_after_target, &needs_run, &err);
    if (ok && (needs_run || should_resume_after_target) && System::CanPauseSystem(false))
      System::PauseSystem(false);
    const QString qerr = QString::fromStdString(err.GetDescription());
    Host::RunOnUIThread([wp, ok, qerr]() {
      if (!wp)
        return;
      if (!ok)
        QMessageBox::warning(wp, wp->tr("Seek failed"), qerr);
      else
      {
        if (wp->m_auto_rebuild_debounce)
          wp->m_auto_rebuild_debounce->stop();
        wp->m_refresh_generation++;
        wp->m_refresh_pending = false;
        wp->refreshTable();
      }
    });
  }, false);
}

void TasEditorWindow::togglePlayPause()
{
  if (!System::IsValid())
    return;

  const bool seek_on_resume =
    m_bookmark_seek_on_resume_checkbox && m_bookmark_seek_on_resume_checkbox->isChecked();
  const u32 bookmark_frame =
    m_bookmark_frame_spin ? static_cast<u32>(std::max(0, m_bookmark_frame_spin->value())) : 0u;

  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread(
    [wp, seek_on_resume, bookmark_frame]() {
      if (!System::IsValid())
        return;

      if (System::IsPaused())
      {
        bool allow_unpause = true;
        if (seek_on_resume && TasSession::IsActive())
        {
          Error err;
          bool needs_run = false;
          if (!TasSession::BeginSeekPlaybackToFrame(bookmark_frame, false, &needs_run, &err))
          {
            allow_unpause = false;
            if (wp)
            {
              const QString qerr = QString::fromStdString(err.GetDescription());
              Host::RunOnUIThread([wp, qerr]() {
                if (wp)
                {
                  QMessageBox::warning(
                    wp, wp->tr("Bookmark seek"),
                    wp->tr("Could not seek to the bookmark; emulation stays paused:\n%1").arg(qerr));
                }
              });
            }
          }
          else if (wp)
          {
            Host::RunOnUIThread([wp]() {
              if (!wp)
                return;
              if (wp->m_auto_rebuild_debounce)
                wp->m_auto_rebuild_debounce->stop();
              wp->m_refresh_generation++;
              wp->m_refresh_pending = false;
              wp->refreshTable();
            });
          }
        }
        if (allow_unpause && System::CanPauseSystem(false))
          System::PauseSystem(false);
      }
      else
      {
        if (System::CanPauseSystem(true))
          System::PauseSystem(true);
      }
    },
    false);
}

void TasEditorWindow::setBookmarkFromCurrentFrame()
{
  if (m_bookmark_frame_spin)
    m_bookmark_frame_spin->setValue(static_cast<int>(m_last_emulation_frame));
}

void TasEditorWindow::seekEmulationStart()
{
  if (!System::IsValid())
    return;

  m_seek_spin->setValue(0);
  seekToFrame();
}

void TasEditorWindow::seekPreviousFrame()
{
  if (!System::IsValid())
    return;

  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread([wp]() {
    const u32 sys_frame = System::GetFrameNumber();
    Host::RunOnUIThread([wp, sys_frame]() {
      if (!wp)
        return;
      const u32 target = sys_frame > 0u ? sys_frame - 1u : 0u;
      wp->m_seek_spin->setValue(static_cast<int>(target));
      wp->seekToFrame();
    });
  }, false);
}

void TasEditorWindow::frameAdvance()
{
  if (!System::IsValid())
    return;

  Host::RunOnCoreThread([]() { System::DoFrameStep(); }, false);
}

void TasEditorWindow::onTableCellDoubleClicked(int row, int column)
{
  if (row < 0)
    return;

  if (column == ColFrame)
  {
    m_seek_spin->setValue(row);
    seekToFrame(true);
    return;
  }

  if (IsAnalogColumn(column))
    editAnalogCell(row, column);
}

void TasEditorWindow::editAnalogCell(int row, int column)
{
  if (!movieManualInputsAllowed() || !IsAnalogColumn(column) || row < 0)
    return;

  const TasFrame before =
    (static_cast<size_t>(row) < m_cached_frames.size()) ? m_cached_frames[static_cast<size_t>(row)] : TasFrame{};
  const TasFrame current = ReadFrameFromTableRow(m_table, row);

  int current_value = 128;
  switch (column)
  {
    case ColP0LX:
      current_value = static_cast<int>((current.pad0_analog >> 16) & 0xFFu);
      break;
    case ColP0LY:
      current_value = static_cast<int>((current.pad0_analog >> 24) & 0xFFu);
      break;
    case ColP0RX:
      current_value = static_cast<int>(current.pad0_analog & 0xFFu);
      break;
    case ColP0RY:
      current_value = static_cast<int>((current.pad0_analog >> 8) & 0xFFu);
      break;
    case ColP1LX:
      current_value = static_cast<int>((current.pad1_analog >> 16) & 0xFFu);
      break;
    case ColP1LY:
      current_value = static_cast<int>((current.pad1_analog >> 24) & 0xFFu);
      break;
    case ColP1RX:
      current_value = static_cast<int>(current.pad1_analog & 0xFFu);
      break;
    case ColP1RY:
      current_value = static_cast<int>((current.pad1_analog >> 8) & 0xFFu);
      break;
    default:
      break;
  }

  bool ok = false;
  const int value = QInputDialog::getInt(this, tr("Edit Analog Input"), tr("Value (0-255):"), current_value, 0, 255,
                                         1, &ok, Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
  if (!ok)
    return;

  QTableWidgetItem* item = m_table->item(row, column);
  if (!item)
  {
    item = new QTableWidgetItem();
    m_table->setItem(row, column, item);
  }

  m_block_table_item_changed = true;
  item->setText(QString::number(value));
  m_block_table_item_changed = false;

  const TasFrame after = ReadFrameFromTableRow(m_table, row);
  if (TasFramesEqual(before, after))
    return;

  applyFrameUpdatesToCore({std::make_pair(static_cast<u32>(row), after)});
  updateCachedFrame(static_cast<u32>(row), after);

  EditCommand cmd;
  cmd.label = tr("Edit Input");
  cmd.rows.push_back(RowEdit{static_cast<u32>(row), before, after});
  pushEditCommand(std::move(cmd));
  noteInputEdits(static_cast<u32>(row), static_cast<u32>(row));
}

void TasEditorWindow::saveMovie()
{
  const QString path = QDir::toNativeSeparators(QFileDialog::getSaveFileName(
    this, tr("Save TAS Movie"), QString(), tr("DuckStation TAS (*.ducktas);;All files (*.*)"), nullptr));
  if (path.isEmpty())
    return;

  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread(
    [wp, path]() {
      if (!wp)
        return;

      std::vector<TasFrame> frames;
      std::vector<u8> anchor;
      u32 anchor_version = 0;
      std::string serial;
      TasSession::CopyFramesForUi(&frames, nullptr, nullptr);
      TasSession::CopyAnchor(&anchor, &anchor_version);
      serial = System::GetGameSerial();

      Host::RunOnUIThread([wp, path, frames = std::move(frames), anchor = std::move(anchor), anchor_version,
                           serial = std::move(serial)]() mutable {
        if (!wp)
          return;

        if (frames.empty())
        {
          QMessageBox::information(wp, wp->tr("TAS Editor"), wp->tr("No frames to save yet."));
          return;
        }

        TasMovieFile::LoadedMovie movie;
        movie.frames = std::move(frames);
        movie.anchor_state = std::move(anchor);
        movie.anchor_version = anchor_version;
        movie.game_serial = std::move(serial);

        Error error;
        if (!TasMovieFile::SaveToFile(path.toUtf8().constData(), movie, &error))
          QMessageBox::critical(wp, wp->tr("Error"), QString::fromStdString(error.GetDescription()));
      });
    },
    false);
}

void TasEditorWindow::loadMovie()
{
  const QString path = QDir::toNativeSeparators(QFileDialog::getOpenFileName(
    this, tr("Open TAS Movie"), QString(), tr("DuckStation TAS (*.ducktas);;All files (*.*)"), nullptr));
  if (path.isEmpty())
    return;

  TasMovieFile::LoadedMovie movie;
  Error error;
  if (!TasMovieFile::LoadFromFile(path.toUtf8().constData(), &movie, &error))
  {
    QMessageBox::critical(this, tr("Error"), QString::fromStdString(error.GetDescription()));
    return;
  }

  std::vector<TasFrame> frames = std::move(movie.frames);
  std::vector<u8> anchor = std::move(movie.anchor_state);
  const u32 anchor_version = movie.anchor_version;

  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread(
    [wp, frames = std::move(frames), anchor = std::move(anchor), anchor_version]() mutable {
      TasSession::StartPlayback(std::move(frames), std::move(anchor), anchor_version);
      Host::RunOnUIThread([wp]() {
        if (!wp)
          return;
        wp->clearEditTracking();
        wp->m_undo_stack.clear();
        wp->m_redo_stack.clear();
        wp->updateUndoRedoActions();
        wp->refreshTable();
      });
    },
    false);
}

void TasEditorWindow::stopTas()
{
  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread([wp]() {
    TasSession::Stop();
    Host::RunOnUIThread([wp]() {
      if (!wp)
        return;
      wp->clearEditTracking();
      wp->m_undo_stack.clear();
      wp->m_redo_stack.clear();
      wp->updateUndoRedoActions();
      wp->refreshTable();
    });
  }, false);
}

bool TasEditorWindow::movieManualInputsAllowed() const
{
  if (m_cached_mode != TasSession::Mode::Editing)
    return false;
  return !m_cached_record_enabled;
}

void TasEditorWindow::noteInputEdits(u32 min_row, u32 max_row)
{
  if (!movieManualInputsAllowed())
    return;

  m_edit_range_min = std::min(m_edit_range_min, min_row);
  m_edit_range_max = std::max(m_edit_range_max, max_row);
  if (m_auto_rebuild_checkbox && m_auto_rebuild_checkbox->isChecked() && m_auto_rebuild_debounce)
    m_auto_rebuild_debounce->start(160);
}

void TasEditorWindow::clearEditTracking()
{
  m_edit_range_min = std::numeric_limits<u32>::max();
  m_edit_range_max = 0;
}

void TasEditorWindow::finishStartReplayFromEditsSnapshot(const bool tas_active, const bool has_anchor,
                                                         const u32 em_frame, const u32 edit_range_min,
                                                         const u32 edit_range_max)
{
  if (!tas_active)
    return;

  u32 target = em_frame;
  if (edit_range_min != std::numeric_limits<u32>::max())
    target = std::max(target, edit_range_max + 1u);

  if (target > 0 && !has_anchor)
  {
    QMessageBox::information(
      this, tr("TAS Editor"),
      tr("Replaying past the first frame needs an embedded anchor savestate. Start recording from a savestate, or "
         "load a movie file that includes an anchor."));
    return;
  }

  m_rebuild_running = true;
  if (m_rebuild_button)
    m_rebuild_button->setEnabled(false);
  if (m_auto_rebuild_checkbox)
    m_auto_rebuild_checkbox->setEnabled(false);

  if (target == 0)
  {
    QPointer<TasEditorWindow> wp(this);
    Host::RunOnCoreThread([wp]() {
      Error err;
      const bool ok = TasSession::SeekPlaybackToFrame(0, &err, nullptr);
      const QString qerr = QString::fromStdString(err.GetDescription());
      Host::RunOnUIThread([wp, ok, qerr]() {
        if (!wp)
          return;
        wp->m_rebuild_running = false;
        wp->m_rebuild_task = nullptr;
        if (wp->m_rebuild_button)
          wp->m_rebuild_button->setEnabled(wp->m_cached_mode != TasSession::Mode::Inactive);
        if (wp->m_auto_rebuild_checkbox)
          wp->m_auto_rebuild_checkbox->setEnabled(wp->m_cached_mode != TasSession::Mode::Inactive);
        if (!ok)
          QMessageBox::warning(wp, wp->tr("TAS replay"), qerr);
        else
          wp->clearEditTracking();
        wp->refreshTable();
      });
    }, false);
    return;
  }

  std::string title = tr("Replaying TAS inputs").toStdString();
  const QString st_q = tr("Rebuilding: anchor → frame %1…").arg(target);
  std::string st = st_q.toStdString();
  const int range =
    static_cast<int>(std::min(target, static_cast<u32>(std::numeric_limits<int>::max() / 4)));

  m_rebuild_task = QtAsyncTaskWithProgressDialog::create(
    this, std::string_view(title.data(), title.size()), std::string_view(st.data(), st.size()), false, true,
    std::max(range, 1), 0, 0.15f, true,
    [this, target](ProgressCallbackWithPrompt* progress) {
      QSemaphore done(0);
      Host::RunOnCoreThread([this, target, progress, &done]() {
        Error err;
        const bool ok = TasSession::SeekPlaybackToFrame(target, &err, progress);
        const QString qerr = QString::fromStdString(err.GetDescription());
        Host::RunOnUIThread([this, ok, qerr, &done]() {
          m_rebuild_running = false;
          m_rebuild_task = nullptr;
          if (m_rebuild_button)
            m_rebuild_button->setEnabled(m_cached_mode != TasSession::Mode::Inactive);
          if (m_auto_rebuild_checkbox)
            m_auto_rebuild_checkbox->setEnabled(m_cached_mode != TasSession::Mode::Inactive);
          if (ok)
            clearEditTracking();
          if (!ok && !qerr.isEmpty())
            QMessageBox::warning(this, tr("TAS replay"), qerr);
          refreshTable();
          done.release();
        });
      },
                      false);
      done.acquire();
      return std::function<void()>{};
    });
}

void TasEditorWindow::startReplayFromEditsInternal()
{
  if (!System::IsValid() || m_rebuild_running)
    return;

  const u32 edit_min = m_edit_range_min;
  const u32 edit_max = m_edit_range_max;

  QPointer<TasEditorWindow> wp(this);
  Host::RunOnCoreThread([wp, edit_min, edit_max]() {
    const bool tas_active = TasSession::IsActive();
    const bool has_anchor = TasSession::HasAnchor();
    const u32 em = System::GetFrameNumber();
    Host::RunOnUIThread([wp, tas_active, has_anchor, em, edit_min, edit_max]() {
      if (!wp)
        return;
      wp->finishStartReplayFromEditsSnapshot(tas_active, has_anchor, em, edit_min, edit_max);
    });
  }, false);
}
