// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include <QtWidgets/QDialog>

class QCheckBox;
class QLineEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;

class TasStartupDialog final : public QDialog
{
public:
  enum class Mode
  {
    FromPowerOn,
    FromSaveStateFile,
    FromSaveStateSlot,
  };

  explicit TasStartupDialog(QWidget* parent);

  Mode mode() const;
  QString savestatePath() const;
  /// When mode() is FromSaveStateSlot: true = global slot, false = current game's per-title slot.
  bool savestateSlotGlobal() const;
  /// Save slot index 1..10 (same numbering as the main emulator UI).
  int savestateSlot() const;

private:
  void browseSavestate();
  void updateSourceWidgets();

  QRadioButton* m_radio_power_on = nullptr;
  QRadioButton* m_radio_savestate_file = nullptr;
  QRadioButton* m_radio_savestate_slot = nullptr;
  QLineEdit* m_savestate_path = nullptr;
  QPushButton* m_browse_savestate = nullptr;
  QSpinBox* m_slot_spin = nullptr;
  QCheckBox* m_slot_global_checkbox = nullptr;
};
