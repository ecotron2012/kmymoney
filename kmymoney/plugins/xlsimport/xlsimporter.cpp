/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "xlsimporter.h"

// ----------------------------------------------------------------------------
// QT Includes

#include <QAction>
#include <QFileDialog>
#include <QFileInfo>
#include <QPointer>
#include <QRegularExpression>
#include <QUrl>

// ----------------------------------------------------------------------------
// KDE Includes

#include <KActionCollection>
#include <KConfigGroup>
#include <KLocalizedString>
#include <KMessageBox>
#include <KPluginFactory>
#include <KSharedConfig>

// ----------------------------------------------------------------------------
// Project Includes

#include "bankstatementparser.h"
#include "importinterface.h"
#include "mymoneyaccount.h"
#include "mymoneyexception.h"
#include "mymoneyfile.h"
#include "mymoneymoney.h"
#include "mymoneypayee.h"
#include "mymoneytransaction.h"
#include "mymoneytransactionfilter.h"
#include "mymoneystatement.h"
#include "spreadsheetreader.h"
#include "statementinterface.h"
#include "viewinterface.h"
#include "xlsimportdialog.h"

namespace {

KConfigGroup mappingGroup()
{
    return KSharedConfig::openConfig(QStringLiteral("kmymoney/xlsimporterrc"))->group(QStringLiteral("AccountMapping"));
}

/// The options are remembered separately for each kind of statement
KConfigGroup optionsGroup(StatementPreset preset)
{
    const auto name = preset == StatementPreset::CreditCard ? QStringLiteral("Options-CreditCard") : QStringLiteral("Options");
    return KSharedConfig::openConfig(QStringLiteral("kmymoney/xlsimporterrc"))->group(name);
}

/// returns @a id if it still references an open account, an empty string otherwise
QString validAccountId(const QString& id)
{
    if (id.isEmpty())
        return {};
    try {
        if (!MyMoneyFile::instance()->account(id).isClosed())
            return id;
    } catch (const MyMoneyException&) {
    }
    return {};
}

/**
 * Finds the payee KMyMoney will assign to an imported payee name. This
 * uses the same algorithm as MyMoneyStatementReader: the payee whose
 * name or match keys match the longest part of the name wins.
 */
QString matchingPayeeId(const QList<MyMoneyPayee>& payees, const QString& importedName)
{
    QMap<int, QString> matchMap;
    for (const auto& payee : payees) {
        bool ignoreCase;
        QStringList keys;
        const auto matchType = payee.matchData(ignoreCase, keys);
        switch (matchType) {
        case eMyMoney::Payee::MatchType::Disabled:
            continue;
        case eMyMoney::Payee::MatchType::Name:
            keys << QRegularExpression::escape(payee.name());
            break;
        case eMyMoney::Payee::MatchType::NameExact:
            keys = QStringList{QStringLiteral("^%1$").arg(QRegularExpression::escape(payee.name()))};
            break;
        case eMyMoney::Payee::MatchType::Key:
            break;
        }
        for (const auto& key : std::as_const(keys)) {
            const QRegularExpression exp(key, ignoreCase ? QRegularExpression::CaseInsensitiveOption : QRegularExpression::NoPatternOption);
            const auto match = exp.match(importedName);
            if (match.hasMatch())
                matchMap[match.capturedLength()] = payee.id();
        }
    }
    return matchMap.isEmpty() ? QString() : matchMap.last();
}

/**
 * Returns true if KMyMoney will be able to derive the category of a
 * transaction with payee @a importedName: the payee exists and either has
 * a default category or has been used in a transaction before (in
 * @a accountId, or in any account if @a accountId is empty).
 */
bool payeeProvidesCategory(const QList<MyMoneyPayee>& payees, const QString& importedName, const QString& accountId)
{
    const auto payeeId = matchingPayeeId(payees, importedName);
    if (payeeId.isEmpty())
        return false;

    const auto file = MyMoneyFile::instance();
    try {
        if (!validAccountId(file->payee(payeeId).defaultAccountId()).isEmpty())
            return true;
        MyMoneyTransactionFilter filter;
        if (!accountId.isEmpty())
            filter.addAccount(accountId);
        filter.addPayee(payeeId);
        QList<MyMoneyTransaction> list;
        file->transactionList(list, filter);
        return !list.isEmpty();
    } catch (const MyMoneyException&) {
        return false;
    }
}

/// Account numbers are compared ignoring dashes, dots, blanks and leading zeros
QString canonicalNumber(const QString& number)
{
    QString result;
    for (const auto& ch : number) {
        if (ch.isLetterOrNumber())
            result.append(ch.toUpper());
    }
    while (result.startsWith(QLatin1Char('0')))
        result.remove(0, 1);
    return result;
}

} // namespace

XlsImporter::XlsImporter(QObject* parent, const KPluginMetaData& metaData, const QVariantList& args)
    : KMyMoneyPlugin::Plugin(parent, metaData, args)
    , m_action(nullptr)
{
    Q_INIT_RESOURCE(xlsimporter);

    setXMLFile(QStringLiteral("xlsimporter.rc"));

    m_action = actionCollection()->addAction(QStringLiteral("file_import_xls"));
    m_action->setText(i18nc("@action:inmenu", "Bank statement spreadsheet (XLS/XLSX)..."));
    connect(m_action, &QAction::triggered, this, &XlsImporter::slotImportFile);
    connect(viewInterface(), &KMyMoneyPlugin::ViewInterface::viewStateChanged, m_action, &QAction::setEnabled);

    qDebug("Plugins: xlsimporter loaded");
}

XlsImporter::~XlsImporter()
{
    qDebug("Plugins: xlsimporter unloaded");
}

QStringList XlsImporter::formatMimeTypes() const
{
    return {QStringLiteral("application/vnd.ms-excel"), QStringLiteral("application/vnd.openxmlformats-officedocument.spreadsheetml.sheet")};
}

bool XlsImporter::isMyFormat(const QString& filename) const
{
    return SpreadsheetReader::detectFormat(filename) != SpreadsheetReader::Format::Unknown;
}

QString XlsImporter::lastError() const
{
    return m_lastError;
}

void XlsImporter::slotImportFile()
{
    const auto url = importInterface()->selectFile(i18nc("@title:window", "Bank statement spreadsheet selection"),
                                                   QStringLiteral("kmymoney-xls-import"),
                                                   i18nc("Filter for QFileDialog", "Excel files (*.xls *.xlsx);;All files (*)"),
                                                   QFileDialog::ExistingFile,
                                                   nullptr);
    if (!url.isValid())
        return;

    const auto filename = url.toLocalFile();
    if (!import(filename) && !m_lastError.isEmpty()) {
        KMessageBox::error(nullptr,
                           i18n("<qt><p>Unable to import <b>%1</b>:</p><p>%2</p></qt>", QFileInfo(filename).fileName(), m_lastError),
                           i18nc("@title:window", "Importing error"));
    }
}

bool XlsImporter::import(const QString& filename)
{
    m_lastError.clear();

    SpreadsheetReader reader;
    if (!reader.read(filename)) {
        m_lastError = reader.lastError();
        return false;
    }

    // use the preset matching the file, fall back to the other one
    auto preset = BankStatementParser::detectPreset(reader.sheets());
    {
        BankStatementData probe;
        QString error;
        if (!BankStatementParser::parse(reader.sheets(), preset, probe, error)) {
            const auto other = preset == StatementPreset::CreditCard ? StatementPreset::CheckingAccount : StatementPreset::CreditCard;
            QString otherError;
            if (!BankStatementParser::parse(reader.sheets(), other, probe, otherError)) {
                m_lastError = error;
                return false;
            }
            preset = other;
        }
    }

    // restore the choices of the last import of this kind of statement
    const auto initialOptions = [this](const BankStatementData& statement) {
        const auto grp = optionsGroup(statement.preset);
        XlsImportOptions initial;
        initial.preset = statement.preset;
        initial.accountId = preselectedAccount(statement);
        initial.depositCategoryId = validAccountId(grp.readEntry("DepositCategory", QString()));
        initial.paymentCategoryId = validAccountId(grp.readEntry("PaymentCategory", QString()));
        initial.categoryOnlyAsFallback = grp.readEntry("CategoryOnlyAsFallback", true);
        initial.installmentsAccountId = validAccountId(grp.readEntry("InstallmentsAccount", QString()));
        initial.payeeFromDescription = grp.readEntry("PayeeFromDescription", true);
        initial.closingBalance = grp.readEntry("ClosingBalance", true);
        return initial;
    };

    QPointer<XlsImportDialog> dlg = new XlsImportDialog(filename, reader.sheets(), preset, initialOptions);
    const bool accepted = dlg->exec() == QDialog::Accepted && dlg;
    if (!accepted) {
        delete dlg;
        return false; // cancelled by the user, m_lastError stays empty
    }
    const auto options = dlg->options();
    const auto data = dlg->statement();
    delete dlg;

    auto grp = optionsGroup(options.preset);
    grp.writeEntry("DepositCategory", options.depositCategoryId);
    grp.writeEntry("PaymentCategory", options.paymentCategoryId);
    grp.writeEntry("CategoryOnlyAsFallback", options.categoryOnlyAsFallback);
    if (options.preset == StatementPreset::CreditCard)
        grp.writeEntry("InstallmentsAccount", options.installmentsAccountId);
    grp.writeEntry("PayeeFromDescription", options.payeeFromDescription);
    if (data.hasClosingBalance)
        grp.writeEntry("ClosingBalance", options.closingBalance);
    grp.sync();

    const auto& accountId = options.accountId;
    const auto payees = MyMoneyFile::instance()->payeeList();

    MyMoneyStatement statement;
    statement.m_accountId = accountId;
    statement.m_strAccountNumber = data.accountNumber;
    statement.m_strAccountName = data.holder;
    statement.m_strCurrency = data.currency;
    statement.m_eType = data.preset == StatementPreset::CreditCard ? eMyMoney::Statement::Type::CreditCard : eMyMoney::Statement::Type::Checkings;
    statement.m_dateBegin = data.dateBegin;
    statement.m_dateEnd = data.dateEnd;
    if (options.closingBalance)
        statement.m_closingBalance = MyMoneyMoney(data.closingBalance, 100);

    for (const auto& mv : std::as_const(data.movements)) {
        MyMoneyStatement::Transaction t;
        t.m_datePosted = mv.date;
        t.m_dateProcessed = mv.date;
        t.m_amount = MyMoneyMoney(mv.amount, 100);
        t.m_strPayee = options.payeeFromDescription ? mv.suggestedPayee() : mv.description;
        t.m_strMemo = mv.description;
        const auto details = movementDetails(mv);
        if (!details.isEmpty())
            t.m_strMemo += QStringLiteral(" (%1)").arg(details);
        t.m_strNumber = mv.document;
        t.m_strBankID = mv.uniqueId;

        // the other side of the transaction: the account holding the
        // installments not yet billed or the default category
        const bool installment = !mv.installment.isEmpty() && !options.installmentsAccountId.isEmpty() && options.installmentsAccountId != accountId;
        const auto& categoryId = installment ? options.installmentsAccountId : (mv.amount < 0 ? options.paymentCategoryId : options.depositCategoryId);
        if (installment) {
            MyMoneyStatement::Split split;
            split.m_accountId = categoryId;
            split.m_strMemo = t.m_strMemo;
            split.m_amount = -t.m_amount;
            t.m_listSplits.append(split);
        } else if (!categoryId.isEmpty() && categoryId != accountId && !(options.categoryOnlyAsFallback && payeeProvidesCategory(payees, t.m_strPayee, accountId))) {
            MyMoneyStatement::Split split;
            split.m_accountId = categoryId;
            split.m_strMemo = t.m_strMemo;
            split.m_amount = -t.m_amount;
            t.m_listSplits.append(split);
        }

        statement.m_listTransactions.append(t);
    }

    if (!accountId.isEmpty())
        rememberAccount(data.accountNumber, accountId);

    statementInterface()->resetMessages();
    const auto ok = statementInterface()->import(statement);
    statementInterface()->showMessages();
    if (!ok)
        m_lastError = i18n("The statement could not be imported.");
    return ok;
}

QString XlsImporter::preselectedAccount(const BankStatementData& data) const
{
    if (data.accountNumber.isEmpty())
        return {};

    const auto file = MyMoneyFile::instance();

    // the account used the last time for this account number
    const auto remembered = mappingGroup().readEntry(canonicalNumber(data.accountNumber), QString());
    if (!remembered.isEmpty()) {
        try {
            const auto acc = file->account(remembered);
            if (!acc.isClosed())
                return acc.id();
        } catch (const MyMoneyException&) {
            // account has been removed in the meantime
        }
    }

    // an account carrying the same account number
    const auto wanted = canonicalNumber(data.accountNumber);
    QList<MyMoneyAccount> accounts;
    file->accountList(accounts);
    for (const auto& acc : std::as_const(accounts)) {
        if (!acc.isAssetLiability() || acc.isClosed() || acc.number().isEmpty())
            continue;
        const auto number = canonicalNumber(acc.number());
        // credit cards only show the last four digits ("****5256")
        if (number == wanted || (data.preset == StatementPreset::CreditCard && wanted.size() == 4 && number.endsWith(wanted)))
            return acc.id();
    }
    return {};
}

void XlsImporter::rememberAccount(const QString& accountNumber, const QString& accountId) const
{
    if (accountNumber.isEmpty())
        return;
    auto grp = mappingGroup();
    grp.writeEntry(canonicalNumber(accountNumber), accountId);
    grp.sync();
}

K_PLUGIN_CLASS_WITH_JSON(XlsImporter, "xlsimporter.json")

#include "xlsimporter.moc"
