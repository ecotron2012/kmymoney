/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef XLSIMPORTDIALOG_H
#define XLSIMPORTDIALOG_H

// ----------------------------------------------------------------------------
// QT Includes

#include <QDialog>
#include <QHash>
#include <QVector>

#include <functional>

// ----------------------------------------------------------------------------
// Project Includes

#include "bankstatementparser.h"

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QTableWidget;

/// The choices the user makes in the import dialog
struct XlsImportOptions {
    StatementPreset preset = StatementPreset::CheckingAccount;
    QString accountId; ///< empty: let KMyMoney ask during import
    bool payeeFromDescription = true;
    bool closingBalance = true;
    QString depositCategoryId; ///< default category (or transfer account) for deposits / payments to the card, empty: none
    QString paymentCategoryId; ///< default category (or transfer account) for payments / card charges, empty: none
    bool categoryOnlyAsFallback = true; ///< only if KMyMoney cannot derive one from the payee
    /// credit cards: installments are transferred from this (liability) account, empty: none
    QString installmentsAccountId;
};

/// Additional information of a movement shown in the preview and stored in the memo
QString movementDetails(const BankMovement& movement);

/**
 * Shows the statement found in the spreadsheet and lets the user choose
 * the kind of statement (preset), the account and the import options.
 * Changing the preset parses the spreadsheet again.
 */
class XlsImportDialog : public QDialog
{
    Q_OBJECT

public:
    /// Provides the initial (remembered) options for a parsed statement
    using InitialOptions = std::function<XlsImportOptions(const BankStatementData&)>;

    XlsImportDialog(const QString& filename,
                    const QList<SpreadsheetSheet>& sheets,
                    StatementPreset preset,
                    const InitialOptions& initialOptions,
                    QWidget* parent = nullptr);

    XlsImportOptions options() const;
    /// The statement parsed with the selected preset, containing only
    /// the movements selected for import
    BankStatementData statement() const;

private:
    void loadPreset(StatementPreset preset);
    void fillSummary(const QString& error);
    void fillPreview();
    /// recomputes the totals after the user changed the type of a movement
    void updateTotals();
    /// checks previous statement balance + movements == closing balance
    void updateVerification();
    void onItemChanged(int row, int column);
    void onAccept();
    /// changes the type of the movement in @a row without triggering onItemChanged()
    void setMovementCredit(int row, bool credit);
    /// font, color and tooltip of a row (corrected type, not imported)
    void updateRowStyle(int row);
    bool isSelected(int row) const;
    int selectedCount() const;
    void setAllSelected(bool selected);
    /// unchecks the movements already in the selected account and those
    /// dated before its last import
    void autoSelect();
    /// loads the corrections remembered for the current preset and applies them
    void applyRememberedCorrections();
    void saveCorrections() const;
    /// lists the new installment purchases whose total must be entered manually
    void updateInstallmentsHint();

    QList<SpreadsheetSheet> m_sheets;
    InitialOptions m_initialOptions;
    BankStatementData m_statement;
    QString m_filename;

    QComboBox* m_presetCombo;
    QFormLayout* m_summary;
    QComboBox* m_accountCombo;
    QLabel* m_depositLabel;
    QLabel* m_paymentLabel;
    QComboBox* m_depositCategoryCombo;
    QComboBox* m_paymentCategoryCombo;
    QLabel* m_installmentsLabel;
    QComboBox* m_installmentsCombo;
    QLabel* m_installmentsHint;
    QCheckBox* m_categoryOnlyAsFallback;
    QCheckBox* m_payeeFromDescription;
    QCheckBox* m_closingBalance;
    QLabel* m_warnings;
    QLabel* m_movementsLabel;
    QLabel* m_verification;
    QLabel* m_autoSelection;
    bool m_verificationFailed;
    bool m_fillingPreview;
    QVector<bool> m_selected; ///< movements to import
    QVector<bool> m_parsedCredit; ///< type of each movement as detected by the parser
    QHash<QString, bool> m_corrections; ///< normalized description -> credit (deposit / payment to the card)
    QTableWidget* m_table;
    QPushButton* m_importButton;
};

#endif
