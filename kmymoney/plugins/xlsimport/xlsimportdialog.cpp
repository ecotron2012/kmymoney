/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "xlsimportdialog.h"

// ----------------------------------------------------------------------------
// QT Includes

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSet>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>

// ----------------------------------------------------------------------------
// KDE Includes

#include <KConfigGroup>
#include <KLocalizedString>
#include <KSharedConfig>
#include <KMessageBox>

// ----------------------------------------------------------------------------
// Project Includes

#include "mymoneyaccount.h"
#include "mymoneyenums.h"
#include "mymoneyexception.h"
#include "mymoneyfile.h"
#include "mymoneymoney.h"
#include "mymoneysplit.h"
#include "mymoneytransaction.h"
#include "mymoneytransactionfilter.h"

namespace {

QString formatAmount(qint64 cents, const QString& currency)
{
    const int prec = (currency == QLatin1String("CLP") && cents % 100 == 0) ? 0 : 2;
    return MyMoneyMoney(cents, 100).formatMoney(QString(), prec);
}

using Entries = QList<QPair<QString, QString>>;

void sortEntries(Entries& entries)
{
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return QString::localeAwareCompare(a.first, b.first) < 0;
    });
}

/// Open asset and liability accounts transactions can be entered in or transferred to
Entries transactionAccounts(bool liabilitiesOnly = false)
{
    const auto file = MyMoneyFile::instance();
    QList<MyMoneyAccount> accounts;
    file->accountList(accounts);
    Entries entries;
    for (const auto& acc : std::as_const(accounts)) {
        if (!acc.isAssetLiability() || acc.isClosed() || file->isStandardAccount(acc.id()))
            continue;
        if (acc.accountType() == eMyMoney::Account::Type::Investment || acc.accountType() == eMyMoney::Account::Type::Stock)
            continue;
        if (liabilitiesOnly && acc.accountGroup() != eMyMoney::Account::Type::Liability)
            continue;
        auto name = file->accountToCategory(acc.id());
        if (!acc.number().isEmpty())
            name += QStringLiteral(" (%1)").arg(acc.number());
        entries.append({name, acc.id()});
    }
    sortEntries(entries);
    return entries;
}

/**
 * Fills @a combo with all open categories below @a parent (income or
 * expense) followed by the accounts a transfer can be made to.
 */
void fillCategoryCombo(QComboBox* combo, const MyMoneyAccount& parent, const Entries& transferAccounts)
{
    const auto file = MyMoneyFile::instance();
    combo->addItem(i18nc("@item:inlistbox no default category", "(None)"), QString());

    QList<MyMoneyAccount> categories;
    file->accountList(categories, parent.accountList(), true);
    Entries entries;
    for (const auto& acc : std::as_const(categories)) {
        if (!acc.isClosed())
            entries.append({file->accountToCategory(acc.id()), acc.id()});
    }
    sortEntries(entries);
    for (const auto& entry : std::as_const(entries))
        combo->addItem(entry.first, entry.second);

    if (!transferAccounts.isEmpty()) {
        combo->insertSeparator(combo->count());
        for (const auto& entry : transferAccounts)
            combo->addItem(i18nc("@item:inlistbox transfer to/from account", "Transfer: %1", entry.first), entry.second);
    }
}

KConfigGroup correctionsGroup(StatementPreset preset)
{
    const auto name = preset == StatementPreset::CreditCard ? QStringLiteral("Corrections-CreditCard") : QStringLiteral("Corrections");
    return KSharedConfig::openConfig(QStringLiteral("kmymoney/xlsimporterrc"))->group(name);
}

/// The key a correction is remembered with: the normalized description
QString correctionKey(const QString& description)
{
    auto key = BankStatementParser::normalize(description);
    // characters with a special meaning in KConfig files
    key.replace(QLatin1Char('='), QLatin1Char(' '));
    key.replace(QLatin1Char('['), QLatin1Char('('));
    key.replace(QLatin1Char(']'), QLatin1Char(')'));
    return key.simplified();
}

/// columns of the preview table
enum Column {
    ImportColumn = 0,
    DateColumn,
    DescriptionColumn,
    DetailsColumn,
    AmountColumn,
    CreditColumn,
    ColumnCount,
};

void selectData(QComboBox* combo, const QString& id)
{
    const auto idx = combo->findData(id);
    combo->setCurrentIndex(idx >= 0 ? idx : 0);
}

} // namespace

QString movementDetails(const BankMovement& movement)
{
    QStringList details;
    if (!movement.channel.isEmpty())
        details << movement.channel;
    if (!movement.installment.isEmpty()) {
        if (movement.purchaseDate.isValid())
            details << i18nc("@info credit card installment", "installment %1, purchased on %2", movement.installment,
                             QLocale().toString(movement.purchaseDate, QLocale::ShortFormat));
        else
            details << i18nc("@info credit card installment", "installment %1", movement.installment);
    }
    return details.join(QStringLiteral(", "));
}

XlsImportDialog::XlsImportDialog(const QString& filename,
                                 const QList<SpreadsheetSheet>& sheets,
                                 StatementPreset preset,
                                 const InitialOptions& initialOptions,
                                 QWidget* parent)
    : QDialog(parent)
    , m_sheets(sheets)
    , m_initialOptions(initialOptions)
    , m_filename(filename)
    , m_presetCombo(new QComboBox(this))
    , m_summary(new QFormLayout)
    , m_accountCombo(new QComboBox(this))
    , m_depositLabel(new QLabel(this))
    , m_paymentLabel(new QLabel(this))
    , m_depositCategoryCombo(new QComboBox(this))
    , m_paymentCategoryCombo(new QComboBox(this))
    , m_installmentsLabel(new QLabel(i18nc("@label:listbox", "Transfer installments (cuotas) from account:"), this))
    , m_installmentsCombo(new QComboBox(this))
    , m_installmentsHint(new QLabel(this))
    , m_categoryOnlyAsFallback(
          new QCheckBox(i18nc("@option:check", "Use the default categories only when KMyMoney cannot derive the category from the payee"), this))
    , m_payeeFromDescription(new QCheckBox(i18nc("@option:check", "Use the text after ':' in the description as payee (e.g. \"Traspaso A:John Doe\" → \"John Doe\")"), this))
    , m_closingBalance(new QCheckBox(i18nc("@option:check", "Store the closing balance of the statement for reconciliation"), this))
    , m_warnings(new QLabel(this))
    , m_movementsLabel(nullptr)
    , m_verification(new QLabel(this))
    , m_autoSelection(new QLabel(this))
    , m_verificationFailed(false)
    , m_fillingPreview(false)
    , m_table(new QTableWidget(0, ColumnCount, this))
    , m_importButton(nullptr)
{
    setWindowTitle(i18nc("@title:window", "Import bank statement spreadsheet"));
    resize(900, 650);

    auto layout = new QVBoxLayout(this);

    // kind of statement
    auto top = new QFormLayout;
    m_presetCombo->addItem(i18nc("@item:inlistbox statement preset", "Checking account statement (cartola de cuenta corriente)"),
                           static_cast<int>(StatementPreset::CheckingAccount));
    m_presetCombo->addItem(i18nc("@item:inlistbox statement preset", "Credit card bill (movimientos facturados)"), static_cast<int>(StatementPreset::CreditCard));
    m_presetCombo->setCurrentIndex(m_presetCombo->findData(static_cast<int>(preset)));
    top->addRow(i18nc("@label:listbox", "Statement type:"), m_presetCombo);
    top->addRow(i18nc("@label", "File:"), new QLabel(QFileInfo(filename).fileName(), this));
    layout->addLayout(top);
    layout->addLayout(m_summary);

    // account selection
    const auto file = MyMoneyFile::instance();
    const auto accounts = transactionAccounts();
    m_accountCombo->addItem(i18nc("@item:inlistbox", "Ask during import / match by account number"), QString());
    for (const auto& entry : accounts)
        m_accountCombo->addItem(entry.first, entry.second);

    auto form = new QFormLayout;
    form->addRow(i18nc("@label:listbox", "Create the transactions in account:"), m_accountCombo);

    // default categories
    fillCategoryCombo(m_depositCategoryCombo, file->income(), accounts);
    fillCategoryCombo(m_paymentCategoryCombo, file->expense(), accounts);
    form->addRow(m_depositLabel, m_depositCategoryCombo);
    form->addRow(m_paymentLabel, m_paymentCategoryCombo);

    // credit cards: account holding the installments not yet billed
    m_installmentsCombo->addItem(i18nc("@item:inlistbox installments are charged to the default category", "(None: use the categories)"), QString());
    const auto liabilities = transactionAccounts(true);
    for (const auto& entry : liabilities)
        m_installmentsCombo->addItem(entry.first, entry.second);
    m_installmentsCombo->setToolTip(
        i18nc("@info:tooltip",
              "Installments of purchases (e.g. 07/24) are entered as transfers from this account, e.g. \"Cuotas por facturar\". "
              "The total of each installment purchase must be entered there manually (expense category ← this account), so the expense is "
              "recorded when buying and the card shows the debt including the installments not yet billed."));
    form->addRow(m_installmentsLabel, m_installmentsCombo);
    layout->addLayout(form);

    m_installmentsHint->setWordWrap(true);
    m_installmentsHint->setStyleSheet(QStringLiteral("color: #2c6fbb;"));
    layout->addWidget(m_installmentsHint);

    layout->addWidget(m_categoryOnlyAsFallback);
    layout->addWidget(m_payeeFromDescription);
    layout->addWidget(m_closingBalance);

    m_warnings->setWordWrap(true);
    m_warnings->setStyleSheet(QStringLiteral("color: #b35900;"));
    layout->addWidget(m_warnings);

    m_verification->setWordWrap(true);
    m_verification->setTextFormat(Qt::RichText);
    layout->addWidget(m_verification);

    m_autoSelection->setWordWrap(true);
    m_autoSelection->setStyleSheet(QStringLiteral("color: #2c6fbb;"));
    m_autoSelection->hide();
    layout->addWidget(m_autoSelection);

    // preview of the movements
    m_table->setHorizontalHeaderLabels({i18nc("@title:column movement is imported", "Import"),
                                        i18nc("@title:column", "Date"),
                                        i18nc("@title:column", "Description"),
                                        i18nc("@title:column", "Details"),
                                        i18nc("@title:column", "Amount"),
                                        QString()});
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->verticalHeader()->hide();
    m_table->horizontalHeader()->setSectionResizeMode(DescriptionColumn, QHeaderView::Stretch);
    m_table->horizontalHeaderItem(ImportColumn)
        ->setToolTip(i18nc("@info:tooltip", "Uncheck the movements that must not be imported, e.g. those already entered in KMyMoney"));

    auto selectionButtons = new QHBoxLayout;
    auto selectAll = new QPushButton(i18nc("@action:button", "Select all"), this);
    auto selectNone = new QPushButton(i18nc("@action:button", "Select none"), this);
    selectionButtons->addWidget(selectAll);
    selectionButtons->addWidget(selectNone);
    selectionButtons->addStretch();
    layout->addLayout(selectionButtons);
    layout->addWidget(m_table, 1);
    connect(selectAll, &QPushButton::clicked, this, [this]() {
        setAllSelected(true);
    });
    connect(selectNone, &QPushButton::clicked, this, [this]() {
        setAllSelected(false);
    });

    auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_importButton = buttons->button(QDialogButtonBox::Ok);
    m_importButton->setText(i18nc("@action:button", "Import"));
    connect(buttons, &QDialogButtonBox::accepted, this, &XlsImportDialog::onAccept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_table, &QTableWidget::cellChanged, this, &XlsImportDialog::onItemChanged);
    connect(m_accountCombo, &QComboBox::currentIndexChanged, this, &XlsImportDialog::autoSelect);
    connect(m_installmentsCombo, &QComboBox::currentIndexChanged, this, &XlsImportDialog::updateInstallmentsHint);
    connect(m_presetCombo, &QComboBox::currentIndexChanged, this, [this]() {
        loadPreset(static_cast<StatementPreset>(m_presetCombo->currentData().toInt()));
    });
    loadPreset(preset);
}

void XlsImportDialog::loadPreset(StatementPreset preset)
{
    QString error;
    const bool ok = BankStatementParser::parse(m_sheets, preset, m_statement, error);
    if (!ok) {
        m_statement = BankStatementData();
        m_statement.preset = preset;
    }
    m_selected.fill(true, m_statement.movements.size());
    applyRememberedCorrections();

    const bool creditCard = preset == StatementPreset::CreditCard;
    if (creditCard) {
        m_depositLabel->setText(i18nc("@label:listbox", "Default category or account for payments to the card:"));
        m_paymentLabel->setText(i18nc("@label:listbox", "Default category for purchases and charges:"));
        m_depositCategoryCombo->setToolTip(i18nc("@info:tooltip", "Usually the checking account the card is paid from (Pago Pesos TEF, Pago automático)"));
        m_paymentCategoryCombo->setToolTip(i18nc("@info:tooltip", "Category assigned to purchases, installments, fees and taxes"));
    } else {
        m_depositLabel->setText(i18nc("@label:listbox", "Default category for deposits:"));
        m_paymentLabel->setText(i18nc("@label:listbox", "Default category for payments:"));
        m_depositCategoryCombo->setToolTip(i18nc("@info:tooltip", "Category assigned to deposits (abonos)"));
        m_paymentCategoryCombo->setToolTip(i18nc("@info:tooltip", "Category assigned to payments (cargos)"));
    }

    m_table->horizontalHeaderItem(CreditColumn)->setText(creditCard ? i18nc("@title:column", "Payment to card") : i18nc("@title:column", "Deposit"));
    m_table->horizontalHeaderItem(CreditColumn)->setToolTip(
        i18nc("@info:tooltip", "Checked: the movement increases the balance (deposit / payment to the card). Uncheck it to turn it into a payment / charge."));

    // the choices remembered for this kind of statement
    const auto initial = m_initialOptions(m_statement);
    selectData(m_accountCombo, initial.accountId);
    selectData(m_depositCategoryCombo, initial.depositCategoryId);
    selectData(m_paymentCategoryCombo, initial.paymentCategoryId);
    selectData(m_installmentsCombo, initial.installmentsAccountId);
    m_installmentsLabel->setVisible(creditCard);
    m_installmentsCombo->setVisible(creditCard);
    m_categoryOnlyAsFallback->setChecked(initial.categoryOnlyAsFallback);
    m_payeeFromDescription->setChecked(initial.payeeFromDescription);
    m_closingBalance->setChecked(m_statement.hasClosingBalance && initial.closingBalance);
    m_closingBalance->setEnabled(m_statement.hasClosingBalance);

    fillSummary(ok ? QString() : error);
    fillPreview();
    autoSelect();
    m_importButton->setEnabled(ok && selectedCount() > 0);
}

void XlsImportDialog::fillSummary(const QString& error)
{
    while (m_summary->rowCount() > 0)
        m_summary->removeRow(0);
    m_movementsLabel = nullptr;

    if (!error.isEmpty()) {
        auto label = new QLabel(i18nc("@info", "The file does not look like this kind of statement: %1", error), this);
        label->setWordWrap(true);
        label->setStyleSheet(QStringLiteral("color: #c0392b;"));
        m_summary->addRow(label);
        m_warnings->hide();
        return;
    }

    const auto& st = m_statement;
    const bool creditCard = st.preset == StatementPreset::CreditCard;
    const auto locale = QLocale();

    if (!st.holder.isEmpty())
        m_summary->addRow(i18nc("@label", "Holder:"), new QLabel(st.holder, this));
    if (!st.accountNumber.isEmpty())
        m_summary->addRow(creditCard ? i18nc("@label", "Card number:") : i18nc("@label", "Account number:"), new QLabel(st.accountNumber, this));
    if (!st.currency.isEmpty())
        m_summary->addRow(i18nc("@label", "Currency:"), new QLabel(st.currency, this));
    m_summary->addRow(i18nc("@label", "Period:"),
                      new QLabel(i18nc("@label statement period", "%1 to %2", locale.toString(st.dateBegin, QLocale::ShortFormat),
                                       locale.toString(st.dateEnd, QLocale::ShortFormat)),
                                 this));
    m_movementsLabel = new QLabel(this);
    m_summary->addRow(i18nc("@label", "Movements:"), m_movementsLabel);
    updateTotals();
    if (creditCard) {
        if (st.closingDate.isValid())
            m_summary->addRow(i18nc("@label", "Billing date:"), new QLabel(locale.toString(st.closingDate, QLocale::ShortFormat), this));
        if (st.hasClosingBalance)
            m_summary->addRow(i18nc("@label", "Billed amount:"), new QLabel(formatAmount(-st.closingBalance, st.currency), this));
        if (st.dueDate.isValid())
            m_summary->addRow(i18nc("@label", "Due date:"), new QLabel(locale.toString(st.dueDate, QLocale::ShortFormat), this));
    } else if (st.hasClosingBalance) {
        m_summary->addRow(i18nc("@label", "Closing balance:"), new QLabel(formatAmount(st.closingBalance, st.currency), this));
    }

    m_warnings->setText(st.warnings.join(QLatin1Char('\n')));
    m_warnings->setVisible(!st.warnings.isEmpty());
}

void XlsImportDialog::updateTotals()
{
    auto& st = m_statement;
    st.totalDebits = 0;
    st.totalCredits = 0;
    for (const auto& mv : std::as_const(st.movements)) {
        if (mv.amount < 0)
            st.totalDebits += -mv.amount;
        else
            st.totalCredits += mv.amount;
    }
    // the totals of the movements that will be imported
    qint64 selectedDebits = 0;
    qint64 selectedCredits = 0;
    for (int i = 0; i < st.movements.size(); ++i) {
        if (!isSelected(i))
            continue;
        const auto amount = st.movements.at(i).amount;
        if (amount < 0)
            selectedDebits += -amount;
        else
            selectedCredits += amount;
    }
    const auto selected = selectedCount();
    if (m_importButton)
        m_importButton->setEnabled(selected > 0);
    if (!m_movementsLabel)
        return;
    const auto count = static_cast<int>(st.movements.size());
    const auto debits = formatAmount(selectedDebits, st.currency);
    const auto credits = formatAmount(selectedCredits, st.currency);
    const auto movements = selected == count ? QString::number(count) : i18nc("@label number of movements", "%1 of %2 selected", selected, count);
    m_movementsLabel->setText(st.preset == StatementPreset::CreditCard
                                  ? i18nc("@label number of movements and totals", "%1 (charges: %2, payments to the card: %3)", movements, debits, credits)
                                  : i18nc("@label number of movements and totals", "%1 (payments: %2, deposits: %3)", movements, debits, credits));
}

void XlsImportDialog::updateVerification()
{
    m_verificationFailed = false;
    const auto& st = m_statement;
    const auto setText = [this](const QString& color, const QString& text) {
        m_verification->setText(QStringLiteral("<span style=\"color:%1\">%2</span>").arg(color, text));
        m_verification->setVisible(!text.isEmpty());
    };

    if (st.movements.isEmpty() || !st.hasClosingBalance) {
        setText(QString(), QString());
        return;
    }
    const auto accountId = m_accountCombo->currentData().toString();
    if (accountId.isEmpty()) {
        setText(QStringLiteral("gray"), i18nc("@info", "Select the account to verify the movements against the previous statement."));
        return;
    }

    MyMoneyAccount account;
    try {
        account = MyMoneyFile::instance()->account(accountId);
    } catch (const MyMoneyException&) {
        setText(QString(), QString());
        return;
    }
    const auto previousDate = QDate::fromString(account.value(QStringLiteral("lastImportedTransactionDate")), Qt::ISODate);
    const auto previousBalanceText = account.value(QStringLiteral("lastStatementBalance"));
    const auto statementDate = st.closingDate.isValid() ? st.closingDate : st.dateEnd;
    const auto locale = QLocale();
    if (!previousDate.isValid() || previousBalanceText.isEmpty()) {
        setText(QStringLiteral("gray"),
                i18nc("@info", "No previous statement imported into this account: the movements cannot be verified against the closing balance."));
        return;
    }
    if (previousDate >= statementDate) {
        setText(QStringLiteral("gray"),
                i18nc("@info", "This account already has a statement up to %1: the movements cannot be verified.",
                      locale.toString(previousDate, QLocale::ShortFormat)));
        return;
    }

    const MyMoneyMoney previous(previousBalanceText);
    // only the movements that will be imported: those already in the
    // account are part of the previous balance
    qint64 selectedSum = 0;
    for (int i = 0; i < st.movements.size(); ++i) {
        if (isSelected(i))
            selectedSum += st.movements.at(i).amount;
    }
    const MyMoneyMoney movements(selectedSum, 100);
    const MyMoneyMoney closing(st.closingBalance, 100);
    const auto expected = previous + movements;
    const bool creditCard = st.preset == StatementPreset::CreditCard;
    // credit card debts are shown as positive amounts
    const auto show = [&](const MyMoneyMoney& value) {
        const auto v = creditCard ? -value : value;
        return v.formatMoney(QString(), st.currency == QLatin1String("CLP") ? 0 : 2);
    };
    if (expected == closing) {
        setText(QStringLiteral("green"),
                creditCard ? i18nc("@info", "✔ Verified: previous debt %1 + charges − payments = billed amount %2.", show(previous), show(closing))
                           : i18nc("@info", "✔ Verified: previous balance %1 + movements = closing balance %2.", show(previous), show(closing)));
    } else {
        m_verificationFailed = true;
        setText(QStringLiteral("#c0392b"),
                creditCard ? i18nc("@info",
                                   "✘ The movements do not add up: previous debt %1 + charges − payments = %2, but the billed amount is %3 (difference %4). "
                                   "Check the type of the movements in the last column and which movements are selected for import.",
                                   show(previous), show(expected), show(closing), show(closing - expected))
                           : i18nc("@info",
                                   "✘ The movements do not add up: previous balance %1 + movements = %2, but the closing balance is %3 (difference %4). "
                                   "Check the type of the movements in the last column and which movements are selected for import.",
                                   show(previous), show(expected), show(closing), show(closing - expected)));
    }
}

void XlsImportDialog::applyRememberedCorrections()
{
    auto& mvs = m_statement.movements;
    m_parsedCredit.resize(mvs.size());
    for (int i = 0; i < mvs.size(); ++i)
        m_parsedCredit[i] = mvs.at(i).amount > 0;

    m_corrections.clear();
    const auto grp = correctionsGroup(m_statement.preset);
    const auto keys = grp.keyList();
    for (const auto& key : keys)
        m_corrections.insert(key, grp.readEntry(key, QString()) == QLatin1String("credit"));

    int corrected = 0;
    for (auto& mv : mvs) {
        const auto it = m_corrections.constFind(correctionKey(mv.description));
        if (it != m_corrections.constEnd() && (mv.amount > 0) != it.value()) {
            mv.amount = -mv.amount;
            ++corrected;
        }
    }
    if (corrected > 0)
        m_statement.warnings.append(i18ncp("@info", "The type of %1 movement was changed using a remembered correction.",
                                           "The type of %1 movements was changed using remembered corrections.", corrected));
}

void XlsImportDialog::saveCorrections() const
{
    auto grp = correctionsGroup(m_statement.preset);
    grp.deleteGroup();
    for (auto it = m_corrections.constBegin(); it != m_corrections.constEnd(); ++it)
        grp.writeEntry(it.key(), it.value() ? QStringLiteral("credit") : QStringLiteral("debit"));
    grp.sync();
}

void XlsImportDialog::setMovementCredit(int row, bool credit)
{
    auto& mv = m_statement.movements[row];
    if ((mv.amount > 0) != credit)
        mv.amount = -mv.amount;

    const bool wasFilling = m_fillingPreview;
    m_fillingPreview = true;
    m_table->item(row, CreditColumn)->setCheckState(credit ? Qt::Checked : Qt::Unchecked);
    m_table->item(row, AmountColumn)->setText(formatAmount(mv.amount, m_statement.currency));
    updateRowStyle(row);
    m_fillingPreview = wasFilling;
}

void XlsImportDialog::updateRowStyle(int row)
{
    const auto& mv = m_statement.movements.at(row);
    const bool credit = mv.amount > 0;
    const bool corrected = credit != m_parsedCredit.value(row, credit);
    const bool selected = isSelected(row);
    const auto palette = m_table->palette();
    const auto disabledText = palette.brush(QPalette::Disabled, QPalette::Text);

    auto font = m_table->font();
    font.setItalic(corrected);
    font.setStrikeOut(!selected);
    QString toolTip;
    if (!selected)
        toolTip = i18nc("@info:tooltip", "This movement will not be imported");
    else if (corrected)
        toolTip = i18nc("@info:tooltip", "Type corrected by you; it will be remembered for movements with this description");

    for (int col = DateColumn; col < ColumnCount; ++col) {
        auto item = m_table->item(row, col);
        if (!item)
            continue;
        if (col != CreditColumn)
            item->setFont(font);
        item->setToolTip(toolTip);
        if (!selected)
            item->setForeground(disabledText);
        else if (col == AmountColumn && mv.amount < 0)
            item->setForeground(Qt::red);
        else
            item->setForeground(palette.text());
    }
}

bool XlsImportDialog::isSelected(int row) const
{
    return m_selected.value(row, true);
}

int XlsImportDialog::selectedCount() const
{
    int count = 0;
    for (int i = 0; i < m_statement.movements.size(); ++i)
        count += isSelected(i) ? 1 : 0;
    return count;
}

void XlsImportDialog::setAllSelected(bool selected)
{
    m_fillingPreview = true;
    for (int row = 0; row < m_statement.movements.size(); ++row) {
        m_selected[row] = selected;
        m_table->item(row, ImportColumn)->setCheckState(selected ? Qt::Checked : Qt::Unchecked);
        updateRowStyle(row);
    }
    m_fillingPreview = false;
    updateTotals();
    updateVerification();
    updateInstallmentsHint();
}

void XlsImportDialog::autoSelect()
{
    const auto& mvs = m_statement.movements;
    m_selected.fill(true, mvs.size());
    int existing = 0;
    int before = 0;
    QDate previousDate;

    const auto accountId = m_accountCombo->currentData().toString();
    if (!accountId.isEmpty() && !mvs.isEmpty()) {
        try {
            const auto file = MyMoneyFile::instance();
            const auto account = file->account(accountId);
            previousDate = QDate::fromString(account.value(QStringLiteral("lastImportedTransactionDate")), Qt::ISODate);

            // the bank ids of the transactions already in the account
            QSet<QString> bankIds;
            MyMoneyTransactionFilter filter(accountId);
            QList<QPair<MyMoneyTransaction, MyMoneySplit>> list;
            file->transactionList(list, filter);
            for (const auto& entry : std::as_const(list)) {
                if (entry.second.accountId() == accountId && !entry.second.bankID().isEmpty())
                    bankIds.insert(entry.second.bankID());
            }

            for (int i = 0; i < mvs.size(); ++i) {
                if (bankIds.contains(mvs.at(i).uniqueId)) {
                    m_selected[i] = false;
                    ++existing;
                } else if (previousDate.isValid() && mvs.at(i).date < previousDate) {
                    // older than the last import: most likely imported before
                    // from a file with a different format (other description)
                    m_selected[i] = false;
                    ++before;
                }
            }
        } catch (const MyMoneyException&) {
        }
    }

    // the table may still show another statement while a preset is loaded
    if (m_table->rowCount() == mvs.size()) {
        m_fillingPreview = true;
        for (int row = 0; row < mvs.size(); ++row) {
            if (auto item = m_table->item(row, ImportColumn)) {
                item->setCheckState(m_selected.at(row) ? Qt::Checked : Qt::Unchecked);
                updateRowStyle(row);
            }
        }
        m_fillingPreview = false;
    }

    QStringList info;
    if (existing > 0)
        info << i18ncp("@info", "%1 movement is already in this account and was unchecked.", "%1 movements are already in this account and were unchecked.", existing);
    if (before > 0)
        info << i18ncp("@info",
                       "%1 movement dated before the last import into this account (%2) was unchecked.",
                       "%1 movements dated before the last import into this account (%2) were unchecked.",
                       before,
                       QLocale().toString(previousDate, QLocale::ShortFormat));
    if (!info.isEmpty())
        info << i18nc("@info", "Check them again if they must be imported.");
    m_autoSelection->setText(info.join(QLatin1Char(' ')));
    m_autoSelection->setVisible(!info.isEmpty());

    updateTotals();
    updateVerification();
    updateInstallmentsHint();
}

void XlsImportDialog::onItemChanged(int row, int column)
{
    if (m_fillingPreview || row < 0 || row >= m_statement.movements.size())
        return;
    if (column == ImportColumn) {
        m_selected[row] = m_table->item(row, ImportColumn)->checkState() == Qt::Checked;
        updateRowStyle(row);
        updateTotals();
        updateVerification();
        updateInstallmentsHint();
        return;
    }
    if (column != CreditColumn)
        return;
    const bool credit = m_table->item(row, CreditColumn)->checkState() == Qt::Checked;
    const auto key = correctionKey(m_statement.movements.at(row).description);

    // remember the correction (or forget it when going back to what the parser detected)
    if (credit == m_parsedCredit.value(row, credit))
        m_corrections.remove(key);
    else
        m_corrections.insert(key, credit);

    // apply it to all movements with the same description
    for (int i = 0; i < m_statement.movements.size(); ++i) {
        if (correctionKey(m_statement.movements.at(i).description) == key)
            setMovementCredit(i, credit);
    }

    updateTotals();
    updateVerification();
}

void XlsImportDialog::updateInstallmentsHint()
{
    QStringList purchases;
    if (m_statement.preset == StatementPreset::CreditCard && !m_installmentsCombo->currentData().toString().isEmpty()) {
        for (int i = 0; i < m_statement.movements.size(); ++i) {
            const auto& mv = m_statement.movements.at(i);
            if (!isSelected(i))
                continue;
            // the first installment of a purchase
            if (mv.installment.startsWith(QLatin1String("01/")) || mv.installment.startsWith(QLatin1String("1/"))) {
                const auto total = mv.installment.section(QLatin1Char('/'), 1).toInt();
                purchases << i18nc("@item new installment purchase: description, number of installments, amount, total",
                                   "%1: %2 × %3 = %4",
                                   mv.description,
                                   total,
                                   formatAmount(-mv.amount, m_statement.currency),
                                   formatAmount(-mv.amount * total, m_statement.currency));
            }
        }
    }
    if (purchases.isEmpty()) {
        m_installmentsHint->hide();
        return;
    }
    m_installmentsHint->setText(i18nc("@info", "New installment purchases: remember to enter their total in \"%1\" (expense category ← that account):\n%2",
                                      m_installmentsCombo->currentText(),
                                      purchases.join(QLatin1Char('\n'))));
    m_installmentsHint->show();
}

void XlsImportDialog::onAccept()
{
    if (m_verificationFailed
        && KMessageBox::warningContinueCancel(this,
                                              i18nc("@info", "The movements do not add up to the closing balance of the statement. Import them anyway?"),
                                              i18nc("@title:window", "Statement does not balance"),
                                              KGuiItem(i18nc("@action:button", "Import anyway")))
            != KMessageBox::Continue)
        return;
    saveCorrections();
    accept();
}

void XlsImportDialog::fillPreview()
{
    const auto locale = QLocale();
    const auto& st = m_statement;
    m_fillingPreview = true;
    m_table->clearContents();
    m_table->setRowCount(st.movements.size());
    for (int row = 0; row < st.movements.size(); ++row) {
        const auto& mv = st.movements.at(row);
        auto import = new QTableWidgetItem;
        import->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        import->setCheckState(isSelected(row) ? Qt::Checked : Qt::Unchecked);
        m_table->setItem(row, ImportColumn, import);
        m_table->setItem(row, DateColumn, new QTableWidgetItem(locale.toString(mv.date, QLocale::ShortFormat)));
        m_table->setItem(row, DescriptionColumn, new QTableWidgetItem(mv.description));
        m_table->setItem(row, DetailsColumn, new QTableWidgetItem(movementDetails(mv)));
        auto amount = new QTableWidgetItem(formatAmount(mv.amount, st.currency));
        amount->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_table->setItem(row, AmountColumn, amount);
        auto credit = new QTableWidgetItem;
        credit->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        credit->setCheckState(mv.amount > 0 ? Qt::Checked : Qt::Unchecked);
        m_table->setItem(row, CreditColumn, credit);
    }
    for (const auto col : {ImportColumn, DateColumn, DetailsColumn, AmountColumn, CreditColumn})
        m_table->resizeColumnToContents(col);
    for (int row = 0; row < st.movements.size(); ++row)
        setMovementCredit(row, st.movements.at(row).amount > 0); // marks remembered corrections
    m_fillingPreview = false;
}

XlsImportOptions XlsImportDialog::options() const
{
    XlsImportOptions o;
    o.preset = m_statement.preset;
    o.accountId = m_accountCombo->currentData().toString();
    o.depositCategoryId = m_depositCategoryCombo->currentData().toString();
    o.paymentCategoryId = m_paymentCategoryCombo->currentData().toString();
    o.categoryOnlyAsFallback = m_categoryOnlyAsFallback->isChecked();
    if (m_statement.preset == StatementPreset::CreditCard)
        o.installmentsAccountId = m_installmentsCombo->currentData().toString();
    o.payeeFromDescription = m_payeeFromDescription->isChecked();
    o.closingBalance = m_closingBalance->isEnabled() && m_closingBalance->isChecked();
    return o;
}

BankStatementData XlsImportDialog::statement() const
{
    // only the movements selected by the user; the closing balance and
    // the period stay those of the statement
    auto result = m_statement;
    result.movements.clear();
    result.totalDebits = 0;
    result.totalCredits = 0;
    for (int i = 0; i < m_statement.movements.size(); ++i) {
        if (!isSelected(i))
            continue;
        const auto& mv = m_statement.movements.at(i);
        result.movements.append(mv);
        if (mv.amount < 0)
            result.totalDebits += -mv.amount;
        else
            result.totalCredits += mv.amount;
    }
    return result;
}
