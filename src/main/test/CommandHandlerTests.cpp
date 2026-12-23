// Copyright 2020 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#include "crypto/KeyUtils.h"
#include "ledger/LedgerTxn.h"
#include "ledger/test/LedgerTestUtils.h"
#include "main/Application.h"
#include "main/CommandHandler.h"
#include "test/Catch2.h"
#include "test/TestAccount.h"
#include "test/TestUtils.h"
#include "test/TxTests.h"
#include "test/test.h"
#include "transactions/SignatureUtils.h"
#include "transactions/TransactionBridge.h"
#include "transactions/TransactionUtils.h"
#include "util/Decoder.h"
#include "util/Math.h"
#include "xdr/Stellar-ledger-entries.h"
#include "xdr/Stellar-transaction.h"
#include "xdrpp/marshal.h"
#include <fmt/format.h>
#include <optional>
#include <stdexcept>

using namespace stellar;
using namespace stellar::txbridge;
using namespace stellar::txtest;

TEST_CASE_VERSIONS("transaction envelope bridge", "[commandhandler]")
{
    VirtualClock clock;
    auto app = createTestApplication(clock, getTestConfig());
    auto& ch = app->getCommandHandler();
    auto baseFee = app->getLedgerManager().getLastTxFee();

    std::string const PENDING_RESULT = "{\"status\":\"PENDING\"}\n";
    auto errorResult = [](TransactionResultCode resultCode, int64_t fee) {
        TransactionResult txRes;
        txRes.feeCharged = fee;
        txRes.result.code(resultCode);
        auto inner = decoder::encode_b64(xdr::xdr_to_opaque(txRes));
        return

            std::string("{\"error\":\"") + inner + "\",\"status\":\"ERROR\"}\n";
    };

    auto sign = [&](auto& signatures, SecretKey const& key, auto... input) {
        auto hash = sha256(xdr::xdr_to_opaque(app->getNetworkID(), input...));
        signatures.emplace_back(SignatureUtils::sign(key, hash));
    };

    auto submit = [&](auto... input) {
        std::string ret;
        auto opaque = decoder::encode_b64(xdr::xdr_to_opaque(input...));
        ch.tx("?blob=" + opaque, ret);
        return ret;
    };

    SECTION("old-style transaction")
    {
        for_all_versions(*app, [&]() {
            closeLedgerOn(*app, 2, 1, 1, 2017);

            auto root = app->getRoot();

            Transaction tx;
            tx.sourceAccount = toMuxedAccount(*root);
            tx.fee = baseFee;
            tx.seqNum = root->nextSequenceNumber();
            tx.operations.emplace_back(payment(*root, 1));

            xdr::xvector<DecoratedSignature, 20> signatures;
            sign(signatures, *root, ENVELOPE_TYPE_TX, tx);
            REQUIRE(submit(tx, signatures) == PENDING_RESULT);
        });
    }

    SECTION("new-style transaction v0")
    {
        auto timeBoundsTest = [&](xdr::pointer<TimeBounds> timeBounds,
                                  std::string const& res) {
            for_all_versions(*app, [&]() {
                closeLedgerOn(*app, 2, 1, 1, 2017);

                auto root = app->getRoot();

                TransactionEnvelope env(ENVELOPE_TYPE_TX_V0);
                auto& tx = env.v0().tx;
                tx.sourceAccountEd25519 = root->getPublicKey().ed25519();
                tx.fee = baseFee;
                tx.seqNum = root->nextSequenceNumber();
                tx.operations.emplace_back(payment(*root, 1));
                tx.timeBounds = timeBounds;

                sign(env.v0().signatures, *root, ENVELOPE_TYPE_TX, 0, tx);

                REQUIRE(submit(env) == res);
            });
        };

        SECTION("valid without timebounds")
        {
            xdr::pointer<TimeBounds> timeBounds;
            timeBoundsTest(timeBounds, PENDING_RESULT);
        }

        SECTION("valid with timebounds and on time")
        {
            xdr::pointer<TimeBounds> timeBounds;
            timeBounds.activate().minTime = getTestDate(31, 12, 2016);
            timeBounds.activate().maxTime = getTestDate(2, 1, 2017);
            timeBoundsTest(timeBounds, PENDING_RESULT);
        }

        SECTION("invalid with timebounds and too early")
        {
            xdr::pointer<TimeBounds> timeBounds;
            timeBounds.activate().minTime = getTestDate(2, 1, 2017);
            timeBounds.activate().maxTime = getTestDate(3, 1, 2017);
            timeBoundsTest(timeBounds, errorResult(txTOO_EARLY, baseFee));
        }

        SECTION("invalid with timebounds and too late")
        {
            xdr::pointer<TimeBounds> timeBounds;
            timeBounds.activate().minTime = getTestDate(30, 12, 2016);
            timeBounds.activate().maxTime = getTestDate(31, 12, 2016);
            timeBoundsTest(timeBounds, errorResult(txTOO_LATE, baseFee));
        }
    }

    auto createV1 = [&]() {
        auto root = app->getRoot();

        TransactionEnvelope env(ENVELOPE_TYPE_TX);
        auto& tx = env.v1().tx;
        tx.sourceAccount = toMuxedAccount(*root);
        tx.fee = baseFee;
        tx.seqNum = root->nextSequenceNumber();
        tx.operations.emplace_back(payment(*root, 1));

        sign(env.v1().signatures, *root, ENVELOPE_TYPE_TX, tx);
        return env;
    };

    SECTION("new-style transaction v1")
    {
        for_versions_to(12, *app, [&]() {
            closeLedgerOn(*app, 2, 1, 1, 2017);
            REQUIRE(submit(createV1()) ==
                    errorResult(txNOT_SUPPORTED, baseFee));
        });

        for_versions_from(13, *app, [&]() {
            closeLedgerOn(*app, 2, 1, 1, 2017);
            REQUIRE(submit(createV1()) == PENDING_RESULT);
        });
    }

    SECTION("fee-bump")
    {
        auto createFeeBump = [&]() {
            auto root = app->getRoot();

            TransactionEnvelope env(ENVELOPE_TYPE_TX_FEE_BUMP);
            auto& fb = env.feeBump().tx;
            fb.feeSource = toMuxedAccount(root->getPublicKey());
            fb.fee = 2 * baseFee;
            fb.innerTx.type(ENVELOPE_TYPE_TX);
            fb.innerTx.v1() = createV1().v1();

            sign(env.feeBump().signatures, *root, ENVELOPE_TYPE_TX_FEE_BUMP,
                 fb);
            return env;
        };

        for_versions_to(12, *app, [&]() {
            closeLedgerOn(*app, 2, 1, 1, 2017);
            REQUIRE(submit(createFeeBump()) ==
                    errorResult(txNOT_SUPPORTED, 2 * baseFee));
        });

        for_versions_from(13, *app, [&]() {
            closeLedgerOn(*app, 2, 1, 1, 2017);
            REQUIRE(submit(createFeeBump()) == PENDING_RESULT);
        });
    }
}

TEST_CASE("manualclose", "[commandhandler]")
{
    auto testManualCloseConfig = [](auto configure, auto issue) {
        VirtualClock clock(VirtualClock::VIRTUAL_TIME);
        Config cfg = getTestConfig();
        configure(cfg);
        auto app = createTestApplication(clock, cfg);
        auto& commandHandler = app->getCommandHandler();
        std::string retStr;
        issue(commandHandler, retStr);
        app->gracefulStop();
    };

    SECTION("'manualclose' is forbidden if MANUAL_CLOSE is not configured")
    {
        testManualCloseConfig(
            [](Config& cfg) {
                cfg.MANUAL_CLOSE = false;
                cfg.RUN_STANDALONE = false;
            },
            [](CommandHandler& handler, std::string& retStr) {
                REQUIRE_THROWS_AS(handler.manualClose("", retStr),
                                  std::invalid_argument);
            });
        testManualCloseConfig(
            [](Config& cfg) {
                cfg.MANUAL_CLOSE = false;
                cfg.RUN_STANDALONE = true;
            },
            [](CommandHandler& handler, std::string& retStr) {
                REQUIRE_THROWS_AS(handler.manualClose("", retStr),
                                  std::invalid_argument);
            });
    }

    SECTION("'manualclose' command without parameters is allowed if "
            "MANUAL_CLOSE is configured")
    {
        testManualCloseConfig(
            [](Config& cfg) {
                cfg.MANUAL_CLOSE = true;
                cfg.RUN_STANDALONE = false;
            },
            [](CommandHandler& handler, std::string& retStr) {
                handler.manualClose("", retStr);
            });
    }

    SECTION("'manualclose' command with parameters is forbidden if "
            "RUN_STANDALONE is not configured")
    {
        testManualCloseConfig(
            [](Config& cfg) {
                cfg.MANUAL_CLOSE = true;
                cfg.RUN_STANDALONE = false;
            },
            [](CommandHandler& handler, std::string& retStr) {
                CHECK_THROWS_AS(handler.manualClose("ledgerSeq=10", retStr),
                                std::invalid_argument);
                REQUIRE_THROWS_AS(handler.manualClose("closeTime=10", retStr),
                                  std::invalid_argument);
            });
    }

    SECTION("'manualclose' command with parameters is allowed if "
            "RUN_STANDALONE is configured")
    {
        testManualCloseConfig(
            [](Config& cfg) {
                cfg.MANUAL_CLOSE = true;
                cfg.RUN_STANDALONE = true;
            },
            [](CommandHandler& handler, std::string& retStr) {
                handler.manualClose("ledgerSeq=20&closeTime=20", retStr);
            });
    }

    VirtualClock clock(VirtualClock::VIRTUAL_TIME);
    auto app = createTestApplication(clock, getTestConfig());
    auto& commandHandler = app->getCommandHandler();

    REQUIRE(app->getConfig().MANUAL_CLOSE);
    REQUIRE(app->getConfig().NODE_IS_VALIDATOR);
    REQUIRE(app->getConfig().RUN_STANDALONE);
    REQUIRE(app->getConfig().FORCE_SCP);

    auto const defaultManualCloseTimeInterval =
        std::chrono::duration_cast<std::chrono::seconds>(
            app->getLedgerManager().getExpectedLedgerCloseTime())
            .count();

    auto lastLedgerNum = [&]() {
        return app->getLedgerManager().getLastClosedLedgerNum();
    };

    auto lastCloseTime = [&]() {
        return app->getLedgerManager()
            .getLastClosedLedgerHeader()
            .header.scpValue.closeTime;
    };

    auto submitClose = [&](std::optional<uint32_t> const& ledgerSeq,
                           std::optional<TimePoint> const& closeTime,
                           std::string& retStr) {
        std::string ledgerSeqParam, closeTimeParam;
        if (ledgerSeq)
        {
            std::stringstream stream;
            stream << *ledgerSeq;
            ledgerSeqParam =
                fmt::format(FMT_STRING("?ledgerSeq={}"), stream.str());
        }
        if (closeTime)
        {
            std::stringstream stream;
            stream << *closeTime;
            closeTimeParam =
                fmt::format(FMT_STRING("?closeTime={}"), stream.str());
        }
        std::string const params = ledgerSeqParam + closeTimeParam;
        commandHandler.manualClose(params, retStr);
    };

    std::optional<uint32_t> noLedgerSeq;
    std::optional<TimePoint> noCloseTime;

    SECTION("manual close with no parameters increments sequence number and "
            "increases close time")
    {
        std::string retStr;
        auto const expectedNewLedgerSeq = lastLedgerNum() + 1;
        auto const minimumExpectedNewCloseTime = lastCloseTime() + 1;
        submitClose(noLedgerSeq, noCloseTime, retStr);
        REQUIRE(lastLedgerNum() == expectedNewLedgerSeq);
        REQUIRE(lastCloseTime() >= minimumExpectedNewCloseTime);
    }

    SECTION("manual close with no parameters rounds fractional virtual time up")
    {
        auto const fractionalVirtualTime =
            VirtualClock::from_time_t(
                VirtualClock::to_time_t(std::chrono::system_clock::now()) + 1) +
            std::chrono::milliseconds(200);
        clock.setCurrentVirtualTime(fractionalVirtualTime);

        std::string retStr;
        auto const expectedNewLedgerSeq = lastLedgerNum() + 1;
        submitClose(noLedgerSeq, noCloseTime, retStr);
        REQUIRE(lastLedgerNum() == expectedNewLedgerSeq);
        REQUIRE(clock.system_now() >= fractionalVirtualTime);
    }

    SECTION("manual close with explicit sequence number parameter sets new "
            "sequence number and increases close time")
    {
        std::vector<uint32_t> const seqNumIncrements{1, 2, 3, 10, 100, 1000000};
        for (auto const& seqNumIncrement : seqNumIncrements)
        {
            std::string retStr;
            auto const curLedgerSeq = lastLedgerNum();
            auto const expectedNewLedgerSeq = curLedgerSeq + seqNumIncrement;
            auto const minimumExpectedNewCloseTime = lastCloseTime() + 1;
            submitClose(std::make_optional<uint32_t>(expectedNewLedgerSeq),
                        noCloseTime, retStr);
            CAPTURE(curLedgerSeq);
            CAPTURE(expectedNewLedgerSeq);
            CAPTURE(retStr);
            REQUIRE(lastLedgerNum() == expectedNewLedgerSeq);
            REQUIRE(lastCloseTime() >= minimumExpectedNewCloseTime);
        }
    }

    SECTION("manual close with explicit close time parameter sets new close "
            "time and current virtual time, and increments sequence number")
    {
        std::vector<TimePoint> const closeTimeIncrements{1,  2,   3,
                                                         10, 100, 1000000};
        for (auto const& closeTimeIncrement : closeTimeIncrements)
        {
            std::string retStr;
            auto const curLedgerSeq = lastLedgerNum();
            auto const curLedgerCloseTime = lastCloseTime();
            auto const expectedNewCloseTime =
                curLedgerCloseTime + closeTimeIncrement;
            submitClose(noLedgerSeq,
                        std::make_optional<TimePoint>(expectedNewCloseTime),
                        retStr);
            CAPTURE(curLedgerCloseTime);
            CAPTURE(expectedNewCloseTime);
            CAPTURE(retStr);
            REQUIRE(lastLedgerNum() == curLedgerSeq + 1);
            REQUIRE(lastCloseTime() == expectedNewCloseTime);
            REQUIRE(lastCloseTime() ==
                    static_cast<TimePoint>(
                        VirtualClock::to_time_t(app->getClock().system_now())));
        }
    }

    auto const maxLedgerNum =
        static_cast<uint32_t>(std::numeric_limits<int32_t>::max() - 1);

    SECTION("manual close sequence number parameter that just barely does not "
            "overflow int32_t is accepted")
    {
        std::string retStr;
        REQUIRE(lastLedgerNum() == LedgerManager::GENESIS_LEDGER_SEQ);
        submitClose(std::make_optional<uint32_t>(maxLedgerNum), noCloseTime,
                    retStr);
        CAPTURE(retStr);
        REQUIRE(lastLedgerNum() == maxLedgerNum);
    }

    SECTION("manual close sequence number parameter that overflows int32_t is "
            "detected and rejected")
    {
        std::string retStr;
        REQUIRE_THROWS_AS(
            submitClose(std::make_optional<uint32_t>(maxLedgerNum + 1),
                        noCloseTime, retStr),
            std::invalid_argument);
    }

    SECTION("manual close sequence number parameter that would not increase "
            "ledger sequence number is detected and rejected")
    {
        uint32_t initialSequenceNumber = LedgerManager::GENESIS_LEDGER_SEQ + 2;
        std::string retStr;

        submitClose(std::make_optional<uint32_t>(initialSequenceNumber),
                    noCloseTime, retStr);

        CHECK_THROWS_AS(
            submitClose(std::make_optional<uint32_t>(initialSequenceNumber - 1),
                        noCloseTime, retStr),
            std::invalid_argument);

        REQUIRE_THROWS_AS(
            submitClose(std::make_optional<uint32_t>(initialSequenceNumber),
                        noCloseTime, retStr),
            std::invalid_argument);
    }

    uint64_t const firstSecondOfYear2200GMT = 7'258'118'400;

    SECTION(
        "manual close time that does not overflow documented limit is accepted")
    {
        std::string retStr;
        REQUIRE(lastLedgerNum() == LedgerManager::GENESIS_LEDGER_SEQ);
        submitClose(noLedgerSeq,
                    std::make_optional<TimePoint>(firstSecondOfYear2200GMT),
                    retStr);
        CAPTURE(retStr);
        REQUIRE(lastCloseTime() == firstSecondOfYear2200GMT);
    }

    SECTION("manual close time that overflows documented limit is detected and "
            "rejected")
    {
        TimePoint const overflowingCloseTime = firstSecondOfYear2200GMT + 1ULL;
        std::string retStr;
        REQUIRE(lastLedgerNum() == LedgerManager::GENESIS_LEDGER_SEQ);
        CAPTURE(retStr);
        REQUIRE_THROWS_AS(
            submitClose(noLedgerSeq,
                        std::make_optional<TimePoint>(overflowingCloseTime),
                        retStr),
            std::invalid_argument);
    }

    SECTION("manual close induces expected transaction applications")
    {
        auto submitTx = [&](TransactionEnvelope const& envelope,
                            std::string& retStr) {
            commandHandler.tx(
                fmt::format(FMT_STRING("?blob={}"),
                            decoder::encode_b64(xdr::xdr_to_opaque(envelope))),
                retStr);
        };

        auto const initialCloseTime = 100;
        std::string retStr;

        submitClose(noLedgerSeq,
                    std::make_optional<TimePoint>(initialCloseTime), retStr);
        REQUIRE(lastLedgerNum() == LedgerManager::GENESIS_LEDGER_SEQ + 1);
        REQUIRE(lastCloseTime() == initialCloseTime);
        REQUIRE(VirtualClock::to_time_t(app->getClock().system_now()) ==
                initialCloseTime);
        auto root = app->getRoot();

        SECTION("A single transaction is applied by a manual close")
        {
            LedgerEntry dle;
            dle.lastModifiedLedgerSeq = lastLedgerNum();
            dle.data.type(DATA);
            auto de = LedgerTestUtils::generateValidDataEntry();
            de.accountID = root->getPublicKey();
            dle.data.data() = de;

            auto dataOp = txtest::manageData(de.dataName, &de.dataValue);
            auto txFrame = root->tx({dataOp});
            submitTx(txFrame->getEnvelope(), retStr);

            {
                LedgerTxn lookupTx(app->getLedgerTxnRoot());
                auto entry = lookupTx.load(LedgerEntryKey(dle));
                REQUIRE(!entry);
            }

            submitClose(noLedgerSeq, noCloseTime, retStr);

            LedgerTxn lookupTx(app->getLedgerTxnRoot());
            auto entry = lookupTx.load(LedgerEntryKey(dle));
            REQUIRE(entry);
        }

        SECTION("A transaction which is submitted on time can become late by "
                "the time of a ledger close")
        {
            LedgerEntry dle;
            dle.lastModifiedLedgerSeq = lastLedgerNum();
            dle.data.type(DATA);
            auto de = LedgerTestUtils::generateValidDataEntry();
            de.accountID = root->getPublicKey();
            dle.data.data() = de;

            auto dataOp = txtest::manageData(de.dataName, &de.dataValue);
            auto txFrame = root->tx({dataOp});
            REQUIRE(txFrame->getEnvelope().type() == stellar::ENVELOPE_TYPE_TX);
            setMinTime(txFrame, 0);
            TimePoint const maxTime =
                lastCloseTime() + defaultManualCloseTimeInterval +
                getUpperBoundCloseTimeOffset(
                    *app, ApplyTime::fromTimePoint(lastCloseTime()));
            setMaxTime(txFrame, maxTime);
            txFrame->getMutableEnvelope().v1().signatures.clear();
            txFrame->addSignature(*root);

            {
                auto valid = txFrame->checkValidForTesting(
                    app->getAppConnector(),
                    *app->getLedgerManager().getLCLView(), 0, 0, 0);
                REQUIRE(valid);
            }

            submitTx(txFrame->getEnvelope(), retStr);

            {
                LedgerTxn lookupTx(app->getLedgerTxnRoot());
                auto entry = lookupTx.load(LedgerEntryKey(dle));
                REQUIRE(!entry);
            }

            SECTION("Ledger closes on time; transaction is applied")
            {
                submitClose(noLedgerSeq, std::make_optional<TimePoint>(maxTime),
                            retStr);

                LedgerTxn lookupTx(app->getLedgerTxnRoot());
                auto entry = lookupTx.load(LedgerEntryKey(dle));
                REQUIRE(entry);
            }

            SECTION("Ledger closes too late; transaction is not applied")
            {
                submitClose(noLedgerSeq,
                            std::make_optional<TimePoint>(maxTime + 1), retStr);

                LedgerTxn lookupTx(app->getLedgerTxnRoot());
                auto entry = lookupTx.load(LedgerEntryKey(dle));
                REQUIRE(!entry);
            }
        }
    }
}

TEST_CASE("endpoints reject requests before setReady", "[commandhandler]")
{
    // Use persistent DB so the second app instance can open the same database
    // without calling newDB.
    Config cfg(getTestConfig(0, Config::TESTDB_BUCKET_DB_PERSISTENT));

    // First app: create the genesis ledger so a valid DB exists on disk.
    {
        VirtualClock clock;
        auto app = createTestApplication(clock, cfg);
    }

    // Second app: open the existing DB but don't start, so
    // loadLastKnownLedger and setReady have not been called.
    VirtualClock clock;
    auto app = createTestApplication(clock, cfg, false, false);
    auto& ch = app->getCommandHandler();

    // Minimal valid param for /tx endpoint
    TransactionEnvelope env(ENVELOPE_TYPE_TX);
    auto blob = decoder::encode_b64(xdr::xdr_to_opaque(env));

    // Make sure we gracefully handle endpoints being called before setReady is
    // called.
    auto result = ch.manualCmd("tx?blob=" + blob);
    REQUIRE(result.find("Core is booting") != std::string::npos);
}

TEST_CASE("toggleoverlayonlymode", "[commandhandler]")
{
    VirtualClock clock;
    auto app = createTestApplication(clock, getTestConfig());
    auto& ch = app->getCommandHandler();
    bool initialMode = app->getRunInOverlayOnlyMode();

    for (int i = 0; i < 5; ++i)
    {
        std::string retStr;
        ch.toggleOverlayOnlyMode("", retStr);

        bool expectedMode = !initialMode;
        if (i % 2 == 1)
        {
            expectedMode = initialMode;
        }

        REQUIRE(app->getRunInOverlayOnlyMode() == expectedMode);

        Json::Value root;
        Json::Reader reader;
        REQUIRE(reader.parse(retStr, root));
        REQUIRE(root["overlay_only_mode"].asBool() == expectedMode);
    }
}

TEST_CASE("deprecated banned account endpoints return warnings",
          "[commandhandler]")
{
    VirtualClock clock;
    auto app = createTestApplication(clock, getTestConfig());
    auto& ch = app->getCommandHandler();

    closeLedgerOn(*app, 2, 1, 1, 2017);

    // banaccounts/unbanaccounts are deprecated no-ops that return warnings
    auto ret = ch.manualCmd(
        "banaccounts?accountids=" +
        KeyUtils::toStrKey(SecretKey::pseudoRandomForTesting().getPublicKey()));
    REQUIRE(ret.find("deprecated") != std::string::npos);
    ret = ch.manualCmd("unbanaccounts");
    REQUIRE(ret.find("deprecated") != std::string::npos);

    // The tx endpoint still accepts the deprecated `force` flag and submits
    // the transaction normally, with a deprecation warning in the response.
    auto root = app->getRoot();
    auto acc = getAccount("forceTestAcc");
    auto tx = root->tx({createAccount(acc.getPublicKey(), 1)});
    auto blob = decoder::encode_b64(xdr::xdr_to_opaque(tx->getEnvelope()));

    std::string txRet;
    ch.tx("?blob=" + blob + "&force=true", txRet);
    REQUIRE(txRet.find("PENDING") != std::string::npos);
    REQUIRE(txRet.find("deprecated") != std::string::npos);
}
