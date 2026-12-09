/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef SPREADSHEETREADER_H
#define SPREADSHEETREADER_H

// ----------------------------------------------------------------------------
// QT Includes

#include <QList>
#include <QString>
#include <QVariant>
#include <QVector>

/**
 * A worksheet as a plain grid of cell values. Each cell is either an
 * invalid QVariant (empty), a double (numeric cell) or a QString.
 */
struct SpreadsheetSheet {
    QString name;
    QVector<QVector<QVariant>> rows;

    QVariant cell(int row, int col) const
    {
        if (row < 0 || row >= rows.size())
            return {};
        const auto& r = rows.at(row);
        if (col < 0 || col >= r.size())
            return {};
        return r.at(col);
    }
    QString text(int row, int col) const
    {
        return cell(row, col).toString().trimmed();
    }
    void setCell(int row, int col, const QVariant& value);
};

/**
 * Minimal reader for Excel workbooks. It extracts the cell values of
 * all worksheets, ignoring formats, styles and formulas (the cached
 * result of a formula is used).
 *
 * Supported formats:
 *  - .xls  (BIFF8, Excel 97-2003, stored in an OLE2 compound document)
 *  - .xlsx (Office Open XML)
 */
class SpreadsheetReader
{
public:
    enum class Format {
        Unknown,
        Xls,
        Xlsx,
    };

    /// Detects the format of @a filename by inspecting its first bytes
    static Format detectFormat(const QString& filename);

    /// Reads @a filename. Returns false and sets lastError() on failure.
    bool read(const QString& filename);

    const QList<SpreadsheetSheet>& sheets() const
    {
        return m_sheets;
    }
    QString lastError() const
    {
        return m_error;
    }

    /// Converts an Excel serial date number (1900 date system) into a QDate
    static QDate excelSerialToDate(double serial);

private:
    bool readXls(const QString& filename);
    bool readXlsx(const QString& filename);

    QList<SpreadsheetSheet> m_sheets;
    QString m_error;
};

#endif
