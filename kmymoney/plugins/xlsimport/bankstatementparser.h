/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef BANKSTATEMENTPARSER_H
#define BANKSTATEMENTPARSER_H

// ----------------------------------------------------------------------------
// QT Includes

#include <QDate>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVector>

// ----------------------------------------------------------------------------
// Project Includes

#include "spreadsheetreader.h"

/**
 * One movement of a bank statement. Amounts are stored in hundredths
 * of the currency unit (cents) to avoid any rounding issue.
 */
struct BankMovement {
    QDate date;
    QString description;
    QString channel;
    QString document;
    qint64 amount = 0; ///< positive: deposit (abono), negative: payment (cargo)
    bool hasBalance = false;
    qint64 balance = 0;
    QString installment; ///< credit cards: "07/24" for installment 7 of 24, empty otherwise
    QDate purchaseDate; ///< credit cards: original purchase date of an installment
    int sourceRow = -1; ///< zero based row in the sheet
    QString uniqueId; ///< stable id used to detect duplicates on re-import

    /// Payee derived from the description, e.g. "Traspaso A:Juan Pérez" -> "Juan Pérez"
    QString suggestedPayee() const;
};

/// The kind of statement contained in the spreadsheet
enum class StatementPreset {
    CheckingAccount = 0, ///< bank account statement ("cartola de cuenta corriente")
    CreditCard = 1, ///< credit card bill ("estado de cuenta / movimientos facturados")
};

struct BankStatementData {
    StatementPreset preset = StatementPreset::CheckingAccount;
    QString sheetName;
    QString holder;
    QString accountNumber;
    QString currency; ///< ISO code if it could be detected
    QDate dateBegin;
    QDate dateEnd;
    bool hasClosingBalance = false;
    qint64 closingBalance = 0;
    QDate closingDate; ///< credit cards: billing date (fecha de facturación)
    QDate dueDate; ///< credit cards: payment due date (pagar hasta)
    qint64 totalDebits = 0; ///< payments (cargos) resp. card charges
    qint64 totalCredits = 0; ///< deposits (abonos) resp. payments to the card
    QVector<BankMovement> movements; ///< in the order found in the file
    QStringList warnings;
};

/**
 * Locates the movements table of a bank statement ("cartola") inside a
 * worksheet and extracts its movements. The header row is detected by
 * keywords (Fecha, Descripción/Glosa/Detalle, Cargos/Débitos, Abonos/Créditos,
 * Monto, Saldo, Canal o Sucursal, N° Documento) so that statements of
 * different Chilean banks (and similar layouts) can be read.
 *
 * With the CreditCard preset the amounts are interpreted as charges to
 * the card (they increase the debt, so they are imported as negative
 * amounts) unless the description identifies a payment to the card
 * ("Pago ...", "Monto cancelado", "Abono ..."). Informational rows
 * (future installments) are skipped, installments of purchases are
 * posted on the billing date and the billed amount ("Monto facturado")
 * becomes the closing balance.
 */
class BankStatementParser
{
public:
    /// Tries all sheets and returns the first one containing movements
    static bool parse(const QList<SpreadsheetSheet>& sheets, StatementPreset preset, BankStatementData& data, QString& error);
    static bool parse(const SpreadsheetSheet& sheet, StatementPreset preset, BankStatementData& data, QString& error);

    /// Guesses the preset from the information found in the sheets
    static StatementPreset detectPreset(const QList<SpreadsheetSheet>& sheets);

    /// Parses an amount like "1.234.567", "40,627.00 ", "-1.190", "(500)" or "$ 1.000"
    static bool parseAmount(const QString& text, qint64& cents);
    /// Lower case, accents removed, whitespace simplified
    static QString normalize(const QString& text);
};

#endif
