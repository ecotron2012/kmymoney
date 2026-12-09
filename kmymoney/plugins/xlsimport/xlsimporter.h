/*
    SPDX-FileCopyrightText: 2026 Cristóbal Carreño
    SPDX-License-Identifier: GPL-2.0-or-later
*/

#ifndef XLSIMPORTER_H
#define XLSIMPORTER_H

// ----------------------------------------------------------------------------
// Project Includes

#include "kmymoneyplugin.h"

class QAction;
struct BankStatementData;

/**
 * Imports the movements of a bank statement exported as Excel
 * spreadsheet (.xls or .xlsx), e.g. the "cartola" of Banco de Chile,
 * and creates the transactions in the account chosen by the user.
 */
class XlsImporter : public KMyMoneyPlugin::Plugin, public KMyMoneyPlugin::ImporterPlugin
{
    Q_OBJECT
    Q_INTERFACES(KMyMoneyPlugin::ImporterPlugin)

public:
    explicit XlsImporter(QObject* parent, const KPluginMetaData& metaData, const QVariantList& args);
    ~XlsImporter() override;

    QStringList formatMimeTypes() const override;
    bool isMyFormat(const QString& filename) const override;
    bool import(const QString& filename) override;
    QString lastError() const override;

protected Q_SLOTS:
    void slotImportFile();

private:
    QString preselectedAccount(const BankStatementData& data) const;
    void rememberAccount(const QString& accountNumber, const QString& accountId) const;

    QAction* m_action;
    QString m_lastError;
};

#endif
