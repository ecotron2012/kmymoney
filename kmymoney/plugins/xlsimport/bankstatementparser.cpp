/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "bankstatementparser.h"

// ----------------------------------------------------------------------------
// QT Includes

#include <QCryptographicHash>
#include <QHash>
#include <QRegularExpression>

#include <cmath>

namespace {

struct Columns {
    int date = -1;
    int description = -1;
    int channel = -1;
    int document = -1;
    int debit = -1;
    int credit = -1;
    int amount = -1;
    int balance = -1;
    int installments = -1;
    int section = -1;

    bool isValid() const
    {
        return date >= 0 && description >= 0 && ((debit >= 0 && credit >= 0) || amount >= 0);
    }
};

bool startsWithAny(const QString& text, const QStringList& keys)
{
    for (const auto& key : keys) {
        if (text.startsWith(key))
            return true;
    }
    return false;
}

bool containsAny(const QString& text, const QStringList& keys)
{
    for (const auto& key : keys) {
        if (text.contains(key))
            return true;
    }
    return false;
}

Columns detectColumns(const SpreadsheetSheet& sheet, int row)
{
    Columns c;
    const auto& cells = sheet.rows.at(row);
    for (int col = 0; col < cells.size(); ++col) {
        const auto h = BankStatementParser::normalize(cells.at(col).toString());
        if (h.isEmpty() || h.size() > 40)
            continue;
        if (h.startsWith(QLatin1String("cuota"))) {
            c.installments = col;
        } else if (h.startsWith(QLatin1String("categoria")) || h.startsWith(QLatin1String("tipo de movimiento"))) {
            c.section = col;
        } else if (h.startsWith(QLatin1String("fecha"))) {
            if (c.date < 0)
                c.date = col;
        } else if (containsAny(h, {QStringLiteral("descrip"), QStringLiteral("glosa"), QStringLiteral("detalle"), QStringLiteral("concepto")})) {
            if (c.description < 0)
                c.description = col;
        } else if (startsWithAny(h, {QStringLiteral("canal"), QStringLiteral("sucursal"), QStringLiteral("oficina")})) {
            c.channel = col;
        } else if (h.startsWith(QLatin1String("saldo"))) {
            c.balance = col;
        } else if (startsWithAny(h, {QStringLiteral("cargo"), QStringLiteral("debito"), QStringLiteral("giro"), QStringLiteral("egreso"), QStringLiteral("retiro")})) {
            c.debit = col;
        } else if (startsWithAny(h, {QStringLiteral("abono"), QStringLiteral("credito"), QStringLiteral("deposito"), QStringLiteral("ingreso")})) {
            c.credit = col;
        } else if (startsWithAny(h, {QStringLiteral("monto"), QStringLiteral("importe")})) {
            c.amount = col;
        } else if (containsAny(h, {QStringLiteral("documento"), QStringLiteral("n doc"), QStringLiteral("nro"), QStringLiteral("operacion"), QStringLiteral("serie")})) {
            c.document = col;
        } else if (h == QLatin1String("movimiento") && c.description < 0) {
            c.description = col;
        }
    }
    return c;
}

QDate parseDate(const QVariant& value, int referenceYear)
{
    if (value.typeId() == QMetaType::Double)
        return SpreadsheetReader::excelSerialToDate(value.toDouble());

    const auto text = value.toString().trimmed();
    if (text.isEmpty())
        return {};

    static const QRegularExpression dmy(QStringLiteral("^(\\d{1,2})[/.\\-](\\d{1,2})(?:[/.\\-](\\d{2,4}))?(?:\\s.*)?$"));
    static const QRegularExpression ymd(QStringLiteral("^(\\d{4})[/.\\-](\\d{1,2})[/.\\-](\\d{1,2})(?:[T\\s].*)?$"));

    auto m = ymd.match(text);
    if (m.hasMatch())
        return QDate(m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).toInt());

    m = dmy.match(text);
    if (m.hasMatch()) {
        int year = referenceYear;
        if (!m.captured(3).isEmpty()) {
            year = m.captured(3).toInt();
            if (year < 100)
                year += 2000;
        }
        return QDate(year, m.captured(2).toInt(), m.captured(1).toInt());
    }
    return {};
}

bool cellAmount(const QVariant& value, qint64& cents)
{
    cents = 0;
    if (!value.isValid())
        return false;
    if (value.typeId() == QMetaType::Double) {
        cents = std::llround(value.toDouble() * 100.0);
        return true;
    }
    return BankStatementParser::parseAmount(value.toString(), cents);
}

QString currencyFromText(const QString& text)
{
    const auto t = BankStatementParser::normalize(text);
    if (t.contains(QLatin1String("clp")) || t.contains(QLatin1String("peso")))
        return QStringLiteral("CLP");
    if (t.contains(QLatin1String("usd")) || t.contains(QLatin1String("dolar")))
        return QStringLiteral("USD");
    if (t.contains(QLatin1String("eur")))
        return QStringLiteral("EUR");
    if (t.contains(QLatin1String("clf")) || t == QLatin1String("uf") || t.contains(QLatin1String("unidad de fomento")))
        return QStringLiteral("CLF");
    return {};
}

/// The first non empty cell to the right of @a col in @a row
QString valueRightOf(const SpreadsheetSheet& sheet, int row, int col)
{
    const auto& cells = sheet.rows.at(row);
    for (int c = col + 1; c < cells.size(); ++c) {
        const auto t = cells.at(c).toString().trimmed();
        if (!t.isEmpty())
            return t;
    }
    return {};
}

/// The cell below @a row / @a col (labels above values, e.g. "Monto Facturado")
QVariant valueBelow(const SpreadsheetSheet& sheet, int row, int col)
{
    return row + 1 < sheet.rows.size() ? sheet.cell(row + 1, col) : QVariant();
}

/// Extracts the visible part of a card number, e.g. "Titular Visa ****5256" -> "****5256"
QString cardNumberFromText(const QString& text)
{
    static const QRegularExpression masked(QStringLiteral("[*xX\\x{2022}]{2,}[\\s-]*(\\d{4})"));
    auto m = masked.match(text);
    if (m.hasMatch())
        return QStringLiteral("****") + m.captured(1);
    static const QRegularExpression digits(QStringLiteral("(\\d{4})\\D*$"));
    m = digits.match(text);
    return m.hasMatch() ? QStringLiteral("****") + m.captured(1) : QString();
}

/// Description of a credit card movement which reduces the debt
bool isCardPayment(const QString& description)
{
    static const QRegularExpression payment(
        QStringLiteral("^(pago|monto cancelado|abono|nota de credito|devolucion|reverso|reversa|anulacion)\\b"));
    return payment.match(BankStatementParser::normalize(description)).hasMatch();
}

/// Splits "Label: value" found in a single cell
QString valueInCell(const QString& cell)
{
    const auto idx = cell.indexOf(QLatin1Char(':'));
    return idx >= 0 ? cell.mid(idx + 1).trimmed() : QString();
}

} // namespace

QString BankMovement::suggestedPayee() const
{
    // "Traspaso A:Fintual Agf S.a.", "Traspaso De:Juan", "Pago:jumbo Nunoa"
    const auto idx = description.indexOf(QLatin1Char(':'));
    if (idx > 0 && idx <= 30) {
        const auto payee = description.mid(idx + 1).trimmed();
        // only if it looks like a name and not like e.g. an account number
        static const QRegularExpression letter(QStringLiteral("\\p{L}"));
        if (payee.contains(letter))
            return payee;
    }
    return description.trimmed();
}

QString BankStatementParser::normalize(const QString& text)
{
    const auto decomposed = text.normalized(QString::NormalizationForm_D);
    QString result;
    result.reserve(decomposed.size());
    for (const auto& ch : decomposed) {
        if (ch.category() == QChar::Mark_NonSpacing)
            continue;
        if (ch == QChar(0x00BA) || ch == QChar(0x00B0)) // º °
            continue;
        result.append(ch.toLower());
    }
    result.replace(QLatin1Char('.'), QLatin1Char(' '));
    return result.simplified();
}

bool BankStatementParser::parseAmount(const QString& input, qint64& cents)
{
    cents = 0;
    QString text = input.trimmed();
    if (text.isEmpty())
        return false;

    bool negative = false;
    if (text.startsWith(QLatin1Char('(')) && text.endsWith(QLatin1Char(')'))) {
        negative = true;
        text = text.mid(1, text.size() - 2);
    }
    QString digits;
    for (const auto& ch : std::as_const(text)) {
        if (ch.isDigit() || ch == QLatin1Char(',') || ch == QLatin1Char('.'))
            digits.append(ch);
        else if (ch == QLatin1Char('-') || ch == QChar(0x2212))
            negative = true;
        else if (ch.isSpace() || ch == QLatin1Char('$') || ch == QLatin1Char('+') || ch.isLetter() || ch == QChar(0x00A0))
            continue;
        else
            return false;
    }
    if (digits.isEmpty() || !digits.at(digits.size() - 1).isDigit())
        return false;

    // determine the decimal separator
    const auto lastComma = digits.lastIndexOf(QLatin1Char(','));
    const auto lastDot = digits.lastIndexOf(QLatin1Char('.'));
    QChar decimal;
    if (lastComma >= 0 && lastDot >= 0) {
        decimal = lastComma > lastDot ? QLatin1Char(',') : QLatin1Char('.');
    } else if (lastComma >= 0 || lastDot >= 0) {
        const QChar sep = lastComma >= 0 ? QLatin1Char(',') : QLatin1Char('.');
        const auto pos = qMax(lastComma, lastDot);
        // a single separator followed by exactly three digits is a
        // thousands separator (e.g. "40.627" in CLP)
        if (digits.count(sep) == 1 && digits.size() - pos - 1 != 3)
            decimal = sep;
    }

    QString intPart = digits;
    QString fracPart;
    if (!decimal.isNull()) {
        const auto pos = digits.lastIndexOf(decimal);
        intPart = digits.left(pos);
        fracPart = digits.mid(pos + 1);
    }
    intPart.remove(QLatin1Char(','));
    intPart.remove(QLatin1Char('.'));
    if (fracPart.contains(QLatin1Char(',')) || fracPart.contains(QLatin1Char('.')))
        return false;
    fracPart = QString(fracPart + QStringLiteral("00")).left(2);

    bool ok = true;
    const qint64 value = (intPart.isEmpty() ? 0 : intPart.toLongLong(&ok)) * 100;
    if (!ok)
        return false;
    cents = value + fracPart.toLongLong();
    if (negative)
        cents = -cents;
    return true;
}

StatementPreset BankStatementParser::detectPreset(const QList<SpreadsheetSheet>& sheets)
{
    for (const auto& sheet : sheets) {
        for (int row = 0; row < qMin<int>(sheet.rows.size(), 40); ++row) {
            for (const auto& cell : sheet.rows.at(row)) {
                const auto t = normalize(cell.toString());
                if (t.startsWith(QLatin1String("tipo de tarjeta")) || t.startsWith(QLatin1String("monto facturado")) || t.startsWith(QLatin1String("numero de tarjeta"))
                    || t.startsWith(QLatin1String("tarjeta de credito")) || t.startsWith(QLatin1String("movimientos facturados")) || t.startsWith(QLatin1String("pago minimo"))
                    || t.startsWith(QLatin1String("cupo total")))
                    return StatementPreset::CreditCard;
            }
        }
    }
    return StatementPreset::CheckingAccount;
}

bool BankStatementParser::parse(const QList<SpreadsheetSheet>& sheets, StatementPreset preset, BankStatementData& data, QString& error)
{
    QString firstError;
    for (const auto& sheet : sheets) {
        BankStatementData candidate;
        QString sheetError;
        if (parse(sheet, preset, candidate, sheetError)) {
            data = candidate;
            return true;
        }
        if (firstError.isEmpty())
            firstError = sheetError;
    }
    error = firstError.isEmpty() ? QStringLiteral("No worksheet found") : firstError;
    return false;
}

bool BankStatementParser::parse(const SpreadsheetSheet& sheet, StatementPreset preset, BankStatementData& data, QString& error)
{
    const bool creditCard = preset == StatementPreset::CreditCard;
    data = BankStatementData();
    data.preset = preset;
    data.sheetName = sheet.name;

    // locate the header row of the movements table
    int headerRow = -1;
    Columns cols;
    for (int row = 0; row < sheet.rows.size() && headerRow < 0; ++row) {
        const auto c = detectColumns(sheet, row);
        if (c.isValid()) {
            headerRow = row;
            cols = c;
        }
    }
    if (headerRow < 0) {
        error = QStringLiteral("Could not find the header row of the movements table (Fecha, Descripción, Cargos/Abonos or Monto)");
        return false;
    }

    // collect statement information above the table
    static const QRegularExpression anyDate(QStringLiteral("(\\d{1,2})/(\\d{1,2})/(\\d{4})"));
    int referenceYear = QDate::currentDate().year();
    for (int row = 0; row < headerRow; ++row) {
        const auto& cells = sheet.rows.at(row);
        for (int col = 0; col < cells.size(); ++col) {
            const auto raw = cells.at(col).toString().trimmed();
            if (raw.isEmpty())
                continue;
            const auto key = normalize(raw);
            auto value = valueInCell(raw);
            if (value.isEmpty())
                value = valueRightOf(sheet, row, col);

            if (data.accountNumber.isEmpty() && (key.startsWith(QLatin1String("cuenta")) || key.startsWith(QLatin1String("n cuenta")) || key.startsWith(QLatin1String("numero de cuenta")) || key.startsWith(QLatin1String("nro cuenta")))) {
                data.accountNumber = value;
            } else if (data.currency.isEmpty() && key.startsWith(QLatin1String("moneda"))) {
                data.currency = currencyFromText(value);
            } else if (data.holder.isEmpty() && (key.startsWith(QLatin1String("sr")) || key.startsWith(QLatin1String("titular")) || key.startsWith(QLatin1String("nombre")) || key.startsWith(QLatin1String("cliente")))) {
                data.holder = value;
            }
            if (creditCard) {
                if (data.accountNumber.isEmpty() && (key.startsWith(QLatin1String("tipo de tarjeta")) || key.startsWith(QLatin1String("tarjeta")) || key.startsWith(QLatin1String("numero de tarjeta")) || key.startsWith(QLatin1String("n tarjeta")))) {
                    data.accountNumber = cardNumberFromText(raw);
                    if (data.accountNumber.isEmpty())
                        data.accountNumber = cardNumberFromText(value);
                } else if (!data.hasClosingBalance && (key.startsWith(QLatin1String("monto facturado")) || key.startsWith(QLatin1String("total facturado")) || key.startsWith(QLatin1String("monto total facturado")))) {
                    qint64 billed = 0;
                    if (cellAmount(valueBelow(sheet, row, col), billed) || BankStatementParser::parseAmount(value, billed)) {
                        data.hasClosingBalance = true;
                        data.closingBalance = -billed; // debt of a liability account
                    }
                } else if (!data.closingDate.isValid() && key.startsWith(QLatin1String("fecha de facturacion"))) {
                    data.closingDate = parseDate(valueBelow(sheet, row, col), referenceYear);
                } else if (!data.dueDate.isValid() && (key.startsWith(QLatin1String("pagar hasta")) || key.startsWith(QLatin1String("fecha de vencimiento")))) {
                    data.dueDate = parseDate(valueBelow(sheet, row, col), referenceYear);
                } else if (data.currency.isEmpty() && key.contains(QLatin1String("movimientos nacionales"))) {
                    data.currency = QStringLiteral("CLP");
                }
            }
            const auto m = anyDate.match(raw);
            if (m.hasMatch())
                referenceYear = m.captured(3).toInt();
        }
    }
    if (creditCard && !data.closingDate.isValid())
        data.warnings.append(QStringLiteral("The billing date (Fecha de Facturación) was not found: installments are posted on their purchase date"));
    if (creditCard && !data.hasClosingBalance)
        data.warnings.append(QStringLiteral("The billed amount (Monto Facturado) was not found"));
    if (data.currency.isEmpty()) {
        // try the column headers, e.g. "Cargos (CLP)"
        for (const auto& cell : sheet.rows.at(headerRow)) {
            const auto t = cell.toString();
            const auto open = t.indexOf(QLatin1Char('('));
            if (open >= 0) {
                data.currency = currencyFromText(t.mid(open));
                if (!data.currency.isEmpty())
                    break;
            }
        }
    }

    // read the movements
    bool foreignSection = false;
    int foreignRows = 0;
    for (int row = headerRow + 1; row < sheet.rows.size(); ++row) {
        auto date = parseDate(sheet.cell(row, cols.date), referenceYear);
        if (!date.isValid()) {
            // credit cards: "Movimientos Nacionales" / "Movimientos Internacionales" sections
            if (creditCard) {
                for (const auto& cell : sheet.rows.at(row)) {
                    const auto t = normalize(cell.toString());
                    if (t.contains(QLatin1String("internacional")) && t.size() < 60)
                        foreignSection = true;
                    else if (t.contains(QLatin1String("nacional")) && t.size() < 60)
                        foreignSection = false;
                }
            }
            continue;
        }
        if (creditCard) {
            if (foreignSection) {
                ++foreignRows;
                continue;
            }
            // future installments are listed for information only
            if (cols.section >= 0 && normalize(sheet.text(row, cols.section)).contains(QLatin1String("informacion")))
                continue;
        }

        BankMovement mv;
        mv.date = date;
        mv.sourceRow = row;
        mv.description = sheet.text(row, cols.description).simplified();
        if (cols.channel >= 0)
            mv.channel = sheet.text(row, cols.channel).simplified();
        if (cols.document >= 0) {
            const auto doc = sheet.cell(row, cols.document);
            mv.document = doc.typeId() == QMetaType::Double ? QString::number(static_cast<qint64>(doc.toDouble())) : doc.toString().trimmed();
        }

        bool ok = false;
        if (cols.amount >= 0) {
            ok = cellAmount(sheet.cell(row, cols.amount), mv.amount);
        } else {
            qint64 debit = 0, credit = 0;
            const bool hasDebit = cellAmount(sheet.cell(row, cols.debit), debit);
            const bool hasCredit = cellAmount(sheet.cell(row, cols.credit), credit);
            ok = hasDebit || hasCredit;
            mv.amount = std::llabs(credit) - std::llabs(debit);
        }
        if (!ok) {
            data.warnings.append(QStringLiteral("Row %1 skipped: no amount").arg(row + 1));
            continue;
        }
        if (mv.amount == 0)
            continue;
        if (creditCard) {
            // the bill lists charges as positive amounts
            mv.amount = isCardPayment(mv.description) ? std::llabs(mv.amount) : -mv.amount;
            if (cols.installments >= 0) {
                static const QRegularExpression installment(QStringLiteral("^\\s*(\\d{1,3})\\s*/\\s*(\\d{1,3})\\s*$"));
                const auto m = installment.match(sheet.text(row, cols.installments));
                if (m.hasMatch() && m.captured(2).toInt() > 1) {
                    mv.installment = QStringLiteral("%1/%2").arg(m.captured(1), m.captured(2));
                    // an installment is part of the debt from the billing date on
                    if (data.closingDate.isValid()) {
                        mv.purchaseDate = date;
                        date = data.closingDate;
                        mv.date = date;
                    }
                }
            }
        }
        if (cols.balance >= 0)
            mv.hasBalance = cellAmount(sheet.cell(row, cols.balance), mv.balance);

        if (mv.amount < 0)
            data.totalDebits += -mv.amount;
        else
            data.totalCredits += mv.amount;
        if (!data.dateBegin.isValid() || date < data.dateBegin)
            data.dateBegin = date;
        if (!data.dateEnd.isValid() || date > data.dateEnd)
            data.dateEnd = date;
        data.movements.append(mv);
    }

    if (foreignRows > 0)
        data.warnings.append(QStringLiteral("%1 international movements were skipped (only national movements are imported)").arg(foreignRows));
    if (creditCard && data.closingDate.isValid() && data.dateEnd.isValid() && data.closingDate > data.dateEnd)
        data.dateEnd = data.closingDate;

    if (data.movements.isEmpty()) {
        error = QStringLiteral("The movements table does not contain any movement");
        return false;
    }

    // Determine the order of the movements (newest first or oldest first)
    // by checking which order is consistent with the running balance, and
    // use the balance after the most recent movement as closing balance.
    const auto& mvs = data.movements;
    bool allHaveBalance = true;
    for (const auto& mv : mvs)
        allHaveBalance &= mv.hasBalance;
    bool descending = mvs.first().date > mvs.last().date;
    if (allHaveBalance && mvs.size() > 1) {
        int asc = 0, desc = 0;
        for (int i = 1; i < mvs.size(); ++i) {
            if (mvs.at(i).balance == mvs.at(i - 1).balance + mvs.at(i).amount)
                ++asc;
            if (mvs.at(i - 1).balance == mvs.at(i).balance + mvs.at(i - 1).amount)
                ++desc;
        }
        if (asc != desc)
            descending = desc > asc;
        const int best = qMax(asc, desc);
        if (best < mvs.size() - 1)
            data.warnings.append(QStringLiteral("The running balance is not consistent in %1 rows").arg(mvs.size() - 1 - best));
    }
    const auto& newest = descending ? mvs.first() : mvs.last();
    if (!creditCard && newest.hasBalance) {
        data.hasClosingBalance = true;
        data.closingBalance = newest.balance;
    }

    // Assign stable ids. Identical movements on the same day (same text and
    // amount) are distinguished by the balance and, if missing, by their
    // position counted from the oldest movement.
    QHash<QString, int> occurrences;
    for (int n = 0; n < data.movements.size(); ++n) {
        const int i = descending ? data.movements.size() - 1 - n : n;
        auto& mv = data.movements[i];
        auto key = QStringLiteral("%1|%2|%3|%4|%5")
                       .arg(mv.date.toString(Qt::ISODate), mv.description, mv.document)
                       .arg(mv.amount)
                       .arg(mv.hasBalance ? QString::number(mv.balance) : QString());
        if (!mv.installment.isEmpty())
            key += QStringLiteral("|%1|%2").arg(mv.installment, mv.purchaseDate.toString(Qt::ISODate));
        const int occurrence = occurrences.value(key, 0);
        occurrences.insert(key, occurrence + 1);
        const auto hash = QCryptographicHash::hash((data.accountNumber + QLatin1Char('|') + key + QLatin1Char('|') + QString::number(occurrence)).toUtf8(),
                                                   QCryptographicHash::Sha1)
                              .toHex()
                              .left(16);
        mv.uniqueId = QStringLiteral("XLS-%1").arg(QString::fromLatin1(hash));
    }

    return true;
}
