// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "tasstartupdialog.h"

#include <QtCore/QDir>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QRadioButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QVBoxLayout>

TasStartupDialog::TasStartupDialog(QWidget* parent)
  : QDialog(parent)
{
  setWindowTitle(tr("TAS Session"));
  setModal(true);

  auto* const intro = new QLabel(
    tr("Deterministic TAS mode forces the CPU interpreter, leaves your GPU renderer as configured, disallows CD "
       "speedups, runahead, rewind, and PGXP, and disables cheats while active."));
  intro->setWordWrap(true);

  m_radio_power_on = new QRadioButton(tr("Start from game start (hard reset)"));
  m_radio_savestate_file = new QRadioButton(tr("Start from savestate file"));
  m_radio_savestate_slot = new QRadioButton(tr("Start from savestate slot"));
  m_radio_power_on->setChecked(true);

  m_savestate_path = new QLineEdit();
  m_savestate_path->setPlaceholderText(tr("Path to .sav / savestate file"));
  m_savestate_path->setEnabled(false);

  m_browse_savestate = new QPushButton(tr("Browse..."));
  m_browse_savestate->setEnabled(false);

  m_slot_spin = new QSpinBox();
  m_slot_spin->setRange(1, 10);
  m_slot_spin->setValue(1);
  m_slot_spin->setEnabled(false);
  m_slot_global_checkbox = new QCheckBox(tr("Global slot (shared across games)"));
  m_slot_global_checkbox->setEnabled(false);
  m_slot_global_checkbox->setToolTip(
    tr("Unchecked: use the numbered save slot for the current game (same as per-game savestates in the main "
       "window). Checked: use the numbered global save slot."));

  auto* const slot_row = new QHBoxLayout();
  slot_row->addWidget(new QLabel(tr("Slot:")));
  slot_row->addWidget(m_slot_spin);
  slot_row->addWidget(m_slot_global_checkbox, 1);

  auto* const path_row = new QHBoxLayout();
  path_row->addWidget(m_savestate_path, 1);
  path_row->addWidget(m_browse_savestate);

  connect(m_radio_power_on, &QRadioButton::toggled, this, [this](bool) { updateSourceWidgets(); });
  connect(m_radio_savestate_file, &QRadioButton::toggled, this, [this](bool) { updateSourceWidgets(); });
  connect(m_radio_savestate_slot, &QRadioButton::toggled, this, [this](bool) { updateSourceWidgets(); });
  connect(m_browse_savestate, &QPushButton::clicked, this, &TasStartupDialog::browseSavestate);

  auto* const form = new QFormLayout();
  form->addRow(m_radio_power_on);
  form->addRow(m_radio_savestate_file);
  form->addRow(tr("Savestate file:"), path_row);
  form->addRow(m_radio_savestate_slot);
  form->addRow(QString(), slot_row);

  auto* const buttons =
    new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, Qt::Horizontal, this);
  connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
    if (mode() == Mode::FromSaveStateFile && savestatePath().isEmpty())
    {
      QMessageBox::warning(this, tr("Missing savestate"),
                            tr("Choose a savestate file, or pick another start option."));
      return;
    }
    accept();
  });
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

  auto* const root = new QVBoxLayout(this);
  root->addWidget(intro);
  root->addLayout(form);
  root->addWidget(buttons);

  updateSourceWidgets();
  resize(520, height());
}

void TasStartupDialog::updateSourceWidgets()
{
  const Mode m = mode();
  const bool file = (m == Mode::FromSaveStateFile);
  const bool slot = (m == Mode::FromSaveStateSlot);
  m_savestate_path->setEnabled(file);
  m_browse_savestate->setEnabled(file);
  m_slot_spin->setEnabled(slot);
  m_slot_global_checkbox->setEnabled(slot);
}

TasStartupDialog::Mode TasStartupDialog::mode() const
{
  if (m_radio_savestate_file->isChecked())
    return Mode::FromSaveStateFile;
  if (m_radio_savestate_slot->isChecked())
    return Mode::FromSaveStateSlot;
  return Mode::FromPowerOn;
}

QString TasStartupDialog::savestatePath() const
{
  return m_savestate_path->text().trimmed();
}

bool TasStartupDialog::savestateSlotGlobal() const
{
  return m_slot_global_checkbox->isChecked();
}

int TasStartupDialog::savestateSlot() const
{
  return m_slot_spin->value();
}

void TasStartupDialog::browseSavestate()
{
  const QString path = QDir::toNativeSeparators(QFileDialog::getOpenFileName(
    this, tr("Select Savestate"), QString(), tr("Save states (*.sav);;All files (*.*)"), nullptr));
  if (!path.isEmpty())
    m_savestate_path->setText(path);
}
