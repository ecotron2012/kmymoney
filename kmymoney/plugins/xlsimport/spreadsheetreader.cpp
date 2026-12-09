/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "spreadsheetreader.h"

// ----------------------------------------------------------------------------
// QT Includes

#include <QDate>
#include <QFile>
#include <QHash>
#include <QXmlStreamReader>

// ----------------------------------------------------------------------------
// KDE Includes

#include <KArchiveDirectory>
#include <KArchiveFile>
#include <KZip>

#include <cstring>

void SpreadsheetSheet::setCell(int row, int col, const QVariant& value)
{
    if (row < 0 || col < 0 || row > 1000000 || col > 16384)
        return;
    if (rows.size() <= row)
        rows.resize(row + 1);
    auto& r = rows[row];
    if (r.size() <= col)
        r.resize(col + 1);
    r[col] = value;
}

namespace {

// ----------------------------------------------------------------------------
// little endian helpers

inline quint64 leBytes(const QByteArray& a, int pos, int count)
{
    if (pos < 0 || pos + count > a.size())
        return 0;
    quint64 value = 0;
    for (int i = count - 1; i >= 0; --i)
        value = (value << 8) | static_cast<quint8>(a.at(pos + i));
    return value;
}

inline quint16 le16(const QByteArray& a, int pos)
{
    return static_cast<quint16>(leBytes(a, pos, 2));
}

inline quint32 le32(const QByteArray& a, int pos)
{
    return static_cast<quint32>(leBytes(a, pos, 4));
}

inline double leDouble(const QByteArray& a, int pos)
{
    const quint64 bits = leBytes(a, pos, 8);
    double d;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

// ----------------------------------------------------------------------------
// OLE2 compound document

class OleFile
{
public:
    bool open(const QByteArray& data, QString& error)
    {
        static const char signature[] = "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1";
        m_data = data;
        if (m_data.size() < 512 || std::memcmp(m_data.constData(), signature, 8) != 0) {
            error = QStringLiteral("not an OLE2 compound document");
            return false;
        }
        const auto sectorShift = le16(m_data, 0x1E);
        const auto miniShift = le16(m_data, 0x20);
        if (sectorShift < 7 || sectorShift > 16 || miniShift > sectorShift) {
            error = QStringLiteral("invalid OLE2 header");
            return false;
        }
        m_sectorSize = 1u << sectorShift;
        m_miniSectorSize = 1u << miniShift;
        m_miniCutoff = le32(m_data, 0x38);
        const auto numFatSectors = le32(m_data, 0x2C);
        const auto firstDirSector = le32(m_data, 0x30);
        const auto firstMiniFatSector = le32(m_data, 0x3C);
        auto difatSector = le32(m_data, 0x44);
        const auto numDifatSectors = le32(m_data, 0x48);

        // collect the list of FAT sectors (DIFAT)
        QVector<quint32> difat;
        for (int i = 0; i < 109; ++i) {
            const auto s = le32(m_data, 0x4C + 4 * i);
            if (s >= MaxRegSect)
                break;
            difat.append(s);
        }
        const quint32 perSector = m_sectorSize / 4;
        for (quint32 n = 0; n < numDifatSectors && difatSector < MaxRegSect; ++n) {
            const auto sector = sectorData(difatSector);
            if (sector.isEmpty())
                break;
            for (quint32 i = 0; i < perSector - 1; ++i) {
                const auto s = le32(sector, 4 * i);
                if (s < MaxRegSect)
                    difat.append(s);
            }
            difatSector = le32(sector, 4 * (perSector - 1));
        }

        // build the FAT
        for (quint32 n = 0; n < numFatSectors && n < static_cast<quint32>(difat.size()); ++n) {
            const auto sector = sectorData(difat.at(n));
            for (quint32 i = 0; i < perSector; ++i)
                m_fat.append(le32(sector, 4 * i));
        }

        // directory
        const auto dir = readChain(firstDirSector, -1);
        for (int pos = 0; pos + 128 <= dir.size(); pos += 128) {
            Entry e;
            const auto nameLen = qMin<int>(le16(dir, pos + 0x40), 64);
            e.name = QString::fromUtf16(reinterpret_cast<const char16_t*>(dir.constData() + pos), qMax(0, nameLen / 2 - 1));
            e.type = static_cast<quint8>(dir.at(pos + 0x42));
            e.start = le32(dir, pos + 0x74);
            e.size = le32(dir, pos + 0x78);
            m_entries.append(e);
        }
        if (m_entries.isEmpty() || m_entries.first().type != 5) {
            error = QStringLiteral("OLE2 root entry missing");
            return false;
        }

        // mini FAT and mini stream
        const auto miniFat = readChain(firstMiniFatSector, -1);
        for (int pos = 0; pos + 4 <= miniFat.size(); pos += 4)
            m_miniFat.append(le32(miniFat, pos));
        m_miniStream = readChain(m_entries.first().start, m_entries.first().size);
        return true;
    }

    QByteArray stream(const QString& name) const
    {
        for (const auto& e : m_entries) {
            if (e.type == 2 && e.name.compare(name, Qt::CaseInsensitive) == 0) {
                if (e.size < m_miniCutoff)
                    return readMiniChain(e.start, e.size);
                return readChain(e.start, e.size);
            }
        }
        return {};
    }

private:
    static constexpr quint32 MaxRegSect = 0xFFFFFFFA;

    struct Entry {
        QString name;
        int type = 0;
        quint32 start = 0;
        qint64 size = 0;
    };

    QByteArray sectorData(quint32 sector) const
    {
        const qint64 offset = (static_cast<qint64>(sector) + 1) * m_sectorSize;
        if (offset + m_sectorSize > m_data.size())
            return {};
        return m_data.mid(offset, m_sectorSize);
    }

    QByteArray readChain(quint32 start, qint64 size) const
    {
        QByteArray result;
        auto sector = start;
        int guard = m_fat.size() + 1;
        while (sector < MaxRegSect && sector < static_cast<quint32>(m_fat.size()) && guard-- > 0) {
            result.append(sectorData(sector));
            if (size >= 0 && result.size() >= size)
                break;
            sector = m_fat.at(sector);
        }
        if (size >= 0)
            result.truncate(size);
        return result;
    }

    QByteArray readMiniChain(quint32 start, qint64 size) const
    {
        QByteArray result;
        auto sector = start;
        int guard = m_miniFat.size() + 1;
        while (sector < MaxRegSect && sector < static_cast<quint32>(m_miniFat.size()) && guard-- > 0) {
            result.append(m_miniStream.mid(static_cast<qint64>(sector) * m_miniSectorSize, m_miniSectorSize));
            if (result.size() >= size)
                break;
            sector = m_miniFat.at(sector);
        }
        result.truncate(size);
        return result;
    }

    QByteArray m_data;
    quint32 m_sectorSize = 512;
    quint32 m_miniSectorSize = 64;
    quint32 m_miniCutoff = 4096;
    QVector<quint32> m_fat;
    QVector<quint32> m_miniFat;
    QByteArray m_miniStream;
    QVector<Entry> m_entries;
};

// ----------------------------------------------------------------------------
// BIFF8

enum BiffRecord : quint16 {
    BiffFormula = 0x0006,
    BiffEof = 0x000A,
    BiffFilePass = 0x002F,
    BiffContinue = 0x003C,
    BiffBoundSheet = 0x0085,
    BiffMulRk = 0x00BD,
    BiffSst = 0x00FC,
    BiffLabelSst = 0x00FD,
    BiffNumber = 0x0203,
    BiffLabel = 0x0204,
    BiffBoolErr = 0x0205,
    BiffString = 0x0207,
    BiffRk = 0x027E,
    BiffBof = 0x0809,
};

/**
 * Reads data that may be split over several records (a record followed
 * by CONTINUE records). Strings split across a record boundary carry a
 * new option flags byte at the beginning of the next record.
 */
class SegmentReader
{
public:
    explicit SegmentReader(const QList<QByteArray>& segments)
        : m_segments(segments)
    {
    }

    bool atEnd()
    {
        normalize();
        return m_seg >= m_segments.size();
    }

    quint8 u8()
    {
        normalize();
        if (m_seg >= m_segments.size())
            return 0;
        return static_cast<quint8>(m_segments.at(m_seg).at(m_off++));
    }
    quint16 u16()
    {
        const quint16 lo = u8();
        return lo | (static_cast<quint16>(u8()) << 8);
    }
    quint32 u32()
    {
        const quint32 lo = u16();
        return lo | (static_cast<quint32>(u16()) << 16);
    }
    void skip(qint64 n)
    {
        while (n-- > 0 && !atEnd())
            ++m_off;
    }

    /// reads an XLUnicodeRichExtendedString / XLUnicodeString (16 bit length)
    QString unicodeString(bool shortLength = false)
    {
        const int cch = shortLength ? u8() : u16();
        const auto flags = u8();
        bool high = flags & 0x01;
        int runs = 0;
        quint32 ext = 0;
        if (flags & 0x08)
            runs = u16();
        if (flags & 0x04)
            ext = u32();

        QString text;
        text.reserve(cch);
        for (int i = 0; i < cch; ++i) {
            if (m_seg < m_segments.size() && m_off >= m_segments.at(m_seg).size()) {
                // character data continues in the next record which
                // starts with a new option flags byte
                ++m_seg;
                m_off = 0;
                if (m_seg >= m_segments.size())
                    break;
                high = u8() & 0x01;
            }
            if (atEnd())
                break;
            text.append(high ? QChar(u16()) : QChar(u8()));
        }
        skip(4 * runs);
        skip(ext);
        return text;
    }

private:
    void normalize()
    {
        while (m_seg < m_segments.size() && m_off >= m_segments.at(m_seg).size()) {
            ++m_seg;
            m_off = 0;
        }
    }

    QList<QByteArray> m_segments;
    int m_seg = 0;
    int m_off = 0;
};

struct Record {
    quint16 type = 0;
    QByteArray data;
};

class RecordStream
{
public:
    explicit RecordStream(const QByteArray& data, int pos = 0)
        : m_data(data)
        , m_pos(pos)
    {
    }

    bool next(Record& rec)
    {
        if (m_pos + 4 > m_data.size())
            return false;
        rec.type = le16(m_data, m_pos);
        const int len = le16(m_data, m_pos + 2);
        rec.data = m_data.mid(m_pos + 4, len);
        m_pos += 4 + len;
        return true;
    }

    quint16 peekType() const
    {
        return le16(m_data, m_pos);
    }

private:
    const QByteArray& m_data;
    int m_pos;
};

double decodeRk(quint32 rk)
{
    double value;
    if (rk & 0x02) {
        value = static_cast<double>(static_cast<qint32>(rk) >> 2);
    } else {
        const quint64 bits = static_cast<quint64>(rk & 0xFFFFFFFCu) << 32;
        std::memcpy(&value, &bits, sizeof(value));
    }
    if (rk & 0x01)
        value /= 100.0;
    return value;
}

QString singleRecordString(const QByteArray& data, int offset)
{
    SegmentReader reader({data.mid(offset)});
    return reader.unicodeString();
}

} // namespace

// ----------------------------------------------------------------------------

SpreadsheetReader::Format SpreadsheetReader::detectFormat(const QString& filename)
{
    QFile f(filename);
    if (!f.open(QIODevice::ReadOnly))
        return Format::Unknown;
    const auto head = f.read(8);
    if (head.startsWith(QByteArray("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8)))
        return Format::Xls;
    if (head.startsWith(QByteArray("PK\x03\x04", 4)))
        return Format::Xlsx;
    return Format::Unknown;
}

QDate SpreadsheetReader::excelSerialToDate(double serial)
{
    if (serial < 1.0 || serial > 2958465.0) // 9999-12-31
        return {};
    return QDate(1899, 12, 30).addDays(static_cast<qint64>(serial));
}

bool SpreadsheetReader::read(const QString& filename)
{
    m_sheets.clear();
    m_error.clear();
    switch (detectFormat(filename)) {
    case Format::Xls:
        return readXls(filename);
    case Format::Xlsx:
        return readXlsx(filename);
    case Format::Unknown:
        break;
    }
    m_error = QStringLiteral("Unknown file format (expected .xls or .xlsx)");
    return false;
}

bool SpreadsheetReader::readXls(const QString& filename)
{
    QFile f(filename);
    if (!f.open(QIODevice::ReadOnly)) {
        m_error = f.errorString();
        return false;
    }
    OleFile ole;
    if (!ole.open(f.readAll(), m_error))
        return false;

    const auto workbook = ole.stream(QStringLiteral("Workbook"));
    if (workbook.isEmpty()) {
        if (!ole.stream(QStringLiteral("Book")).isEmpty())
            m_error = QStringLiteral("Excel 5/95 files are not supported, please save the file in a newer format");
        else
            m_error = QStringLiteral("No workbook found in file");
        return false;
    }

    // --- workbook globals
    struct SheetInfo {
        quint32 pos;
        QString name;
    };
    QVector<SheetInfo> sheetInfos;
    QStringList sst;

    RecordStream globals(workbook);
    Record rec;
    if (!globals.next(rec) || rec.type != BiffBof || le16(rec.data, 0) != 0x0600) {
        m_error = QStringLiteral("Only Excel 97-2003 (BIFF8) .xls files are supported");
        return false;
    }
    while (globals.next(rec) && rec.type != BiffEof) {
        switch (rec.type) {
        case BiffFilePass:
            m_error = QStringLiteral("The workbook is password protected");
            return false;
        case BiffBoundSheet: {
            // only regular worksheets (type 0)
            if (static_cast<quint8>(rec.data.at(5)) == 0) {
                SegmentReader reader({rec.data.mid(6)});
                sheetInfos.append({le32(rec.data, 0), reader.unicodeString(true)});
            }
            break;
        }
        case BiffSst: {
            QList<QByteArray> segments{rec.data.mid(8)};
            const auto unique = le32(rec.data, 4);
            while (globals.peekType() == BiffContinue && globals.next(rec))
                segments.append(rec.data);
            SegmentReader reader(segments);
            for (quint32 i = 0; i < unique && !reader.atEnd(); ++i)
                sst.append(reader.unicodeString());
            break;
        }
        default:
            break;
        }
    }

    // --- worksheets
    for (const auto& info : sheetInfos) {
        SpreadsheetSheet sheet;
        sheet.name = info.name;
        RecordStream records(workbook, info.pos);
        if (!records.next(rec) || rec.type != BiffBof)
            continue;
        int formulaRow = -1, formulaCol = -1;
        while (records.next(rec) && rec.type != BiffEof) {
            const auto& d = rec.data;
            switch (rec.type) {
            case BiffLabelSst: {
                const auto idx = le32(d, 6);
                if (idx < static_cast<quint32>(sst.size()))
                    sheet.setCell(le16(d, 0), le16(d, 2), sst.at(idx));
                break;
            }
            case BiffLabel:
                sheet.setCell(le16(d, 0), le16(d, 2), singleRecordString(d, 6));
                break;
            case BiffNumber:
                sheet.setCell(le16(d, 0), le16(d, 2), leDouble(d, 6));
                break;
            case BiffRk:
                sheet.setCell(le16(d, 0), le16(d, 2), decodeRk(le32(d, 6)));
                break;
            case BiffMulRk: {
                const int row = le16(d, 0);
                int col = le16(d, 2);
                for (int pos = 4; pos + 6 <= d.size() - 2; pos += 6, ++col)
                    sheet.setCell(row, col, decodeRk(le32(d, pos + 2)));
                break;
            }
            case BiffBoolErr:
                if (d.size() >= 8 && d.at(7) == 0)
                    sheet.setCell(le16(d, 0), le16(d, 2), static_cast<double>(static_cast<quint8>(d.at(6))));
                break;
            case BiffFormula: {
                const int row = le16(d, 0);
                const int col = le16(d, 2);
                if (le16(d, 12) != 0xFFFF) {
                    sheet.setCell(row, col, leDouble(d, 6));
                } else if (d.at(6) == 0) {
                    // string result follows in a STRING record
                    formulaRow = row;
                    formulaCol = col;
                } else if (d.at(6) == 1) {
                    sheet.setCell(row, col, static_cast<double>(static_cast<quint8>(d.at(8))));
                }
                break;
            }
            case BiffString:
                if (formulaRow >= 0) {
                    QList<QByteArray> segments{d};
                    while (records.peekType() == BiffContinue && records.next(rec))
                        segments.append(rec.data);
                    SegmentReader reader(segments);
                    sheet.setCell(formulaRow, formulaCol, reader.unicodeString());
                    formulaRow = formulaCol = -1;
                }
                break;
            default:
                break;
            }
        }
        m_sheets.append(sheet);
    }

    if (m_sheets.isEmpty()) {
        m_error = QStringLiteral("The workbook does not contain any worksheet");
        return false;
    }
    return true;
}

// ----------------------------------------------------------------------------
// XLSX

namespace {

QByteArray zipFileData(const KArchiveDirectory* root, QString path)
{
    if (path.startsWith(QLatin1Char('/')))
        path.remove(0, 1);
    const auto entry = root->entry(path);
    if (entry && entry->isFile())
        return static_cast<const KArchiveFile*>(entry)->data();
    return {};
}

/// Converts a cell reference such as "AB12" into zero based row/column
bool parseCellRef(const QString& ref, int& row, int& col)
{
    int c = 0;
    int i = 0;
    for (; i < ref.size() && ref.at(i).isLetter(); ++i)
        c = c * 26 + (ref.at(i).toUpper().unicode() - 'A' + 1);
    bool ok = false;
    const int r = QStringView(ref).mid(i).toInt(&ok);
    if (!ok || c == 0 || r == 0)
        return false;
    row = r - 1;
    col = c - 1;
    return true;
}

/// Collects the text of all <t> elements below the current element
/// (skipping phonetic runs) and positions the reader on its end element
QString collectText(QXmlStreamReader& xml)
{
    QString text;
    int depth = 0;
    int phonetic = 0;
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::StartElement) {
            if (xml.name() == QLatin1String("t") && phonetic == 0) {
                // readElementText() consumes the matching end element
                text += xml.readElementText(QXmlStreamReader::IncludeChildElements);
                continue;
            }
            if (xml.name() == QLatin1String("rPh"))
                ++phonetic;
            ++depth;
        } else if (token == QXmlStreamReader::EndElement) {
            if (depth == 0)
                break;
            if (xml.name() == QLatin1String("rPh"))
                --phonetic;
            --depth;
        }
    }
    return text;
}

} // namespace

bool SpreadsheetReader::readXlsx(const QString& filename)
{
    KZip zip(filename);
    if (!zip.open(QIODevice::ReadOnly)) {
        m_error = zip.errorString();
        return false;
    }
    const auto root = zip.directory();

    // shared strings
    QStringList shared;
    {
        QXmlStreamReader xml(zipFileData(root, QStringLiteral("xl/sharedStrings.xml")));
        while (!xml.atEnd()) {
            if (xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("si"))
                shared.append(collectText(xml));
        }
    }

    // relationships: id -> target
    QHash<QString, QString> rels;
    {
        QXmlStreamReader xml(zipFileData(root, QStringLiteral("xl/_rels/workbook.xml.rels")));
        while (!xml.atEnd()) {
            if (xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("Relationship")) {
                auto target = xml.attributes().value(QLatin1String("Target")).toString();
                if (!target.startsWith(QLatin1Char('/')))
                    target.prepend(QLatin1String("xl/"));
                rels.insert(xml.attributes().value(QLatin1String("Id")).toString(), target);
            }
        }
    }

    // sheets in workbook order
    QList<QPair<QString, QString>> sheetFiles;
    {
        QXmlStreamReader xml(zipFileData(root, QStringLiteral("xl/workbook.xml")));
        while (!xml.atEnd()) {
            if (xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("sheet")) {
                QString rid;
                for (const auto& attr : xml.attributes()) {
                    if (attr.name() == QLatin1String("id"))
                        rid = attr.value().toString();
                }
                if (rels.contains(rid))
                    sheetFiles.append({xml.attributes().value(QLatin1String("name")).toString(), rels.value(rid)});
            }
        }
    }
    if (sheetFiles.isEmpty())
        sheetFiles.append({QStringLiteral("Sheet1"), QStringLiteral("xl/worksheets/sheet1.xml")});

    for (const auto& sheetFile : std::as_const(sheetFiles)) {
        const auto data = zipFileData(root, sheetFile.second);
        if (data.isEmpty())
            continue;
        SpreadsheetSheet sheet;
        sheet.name = sheetFile.first;
        QXmlStreamReader xml(data);
        int row = -1;
        int col = -1;
        while (!xml.atEnd()) {
            if (xml.readNext() != QXmlStreamReader::StartElement)
                continue;
            if (xml.name() == QLatin1String("row")) {
                bool ok;
                const int r = xml.attributes().value(QLatin1String("r")).toInt(&ok);
                row = ok ? r - 1 : row + 1;
                col = -1;
            } else if (xml.name() == QLatin1String("c")) {
                const auto ref = xml.attributes().value(QLatin1String("r")).toString();
                const auto type = xml.attributes().value(QLatin1String("t")).toString();
                int r, c;
                if (parseCellRef(ref, r, c)) {
                    row = r;
                    col = c;
                } else {
                    ++col;
                }
                QString value;
                bool inlineStr = false;
                while (!xml.atEnd()) {
                    const auto token = xml.readNext();
                    if (token == QXmlStreamReader::EndElement && xml.name() == QLatin1String("c"))
                        break;
                    if (token == QXmlStreamReader::StartElement) {
                        if (xml.name() == QLatin1String("v")) {
                            value = xml.readElementText();
                        } else if (xml.name() == QLatin1String("is")) {
                            value = collectText(xml);
                            inlineStr = true;
                        }
                    }
                }
                if (inlineStr || type == QLatin1String("str") || type == QLatin1String("inlineStr")) {
                    sheet.setCell(row, col, value);
                } else if (type == QLatin1String("s")) {
                    const int idx = value.toInt();
                    if (idx >= 0 && idx < shared.size())
                        sheet.setCell(row, col, shared.at(idx));
                } else if (type == QLatin1String("e")) {
                    // error value, ignore
                } else if (!value.isEmpty()) {
                    bool ok;
                    const double d = value.toDouble(&ok);
                    sheet.setCell(row, col, ok ? QVariant(d) : QVariant(value));
                }
            }
        }
        m_sheets.append(sheet);
    }

    if (m_sheets.isEmpty()) {
        m_error = QStringLiteral("The workbook does not contain any worksheet");
        return false;
    }
    return true;
}
