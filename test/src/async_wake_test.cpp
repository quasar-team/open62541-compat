/* © Copyright CERN, 2026.  All rights not expressly granted are reserved.
 * async_wake_test.cpp
 *
 *  Created on: 8 Dec, 2026
 *      Author: Olivier Arnaez <olivier.arnaez@cern.ch>
 *
 *  This file is part of Quasar.
 *
 *  Quasar is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Lesser General Public Licence as published by
 *  the Free Software Foundation, either version 3 of the Licence.
 *
 *  Quasar is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Lesser General Public Licence for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public License
 *  along with Quasar.  If not, see <http://www.gnu.org/licenses/>.
 */

// Deterministic tests of the EventLoop wake-up done by AsyncOperations::push(): the EventLoop of a (not running)
// UA_Server gets its addDelayedCallback and cancel replaced by spies, so the tests check what push() schedules and
// run the delayed callback themselves, as the EventLoop would at its next iteration. No wall-clock thresholds.

#include <memory>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

#include <async_operations.h>

namespace
{

struct EventLoopSpy
{
    std::vector<UA_DelayedCallback*> added; // delayed callbacks added and not run yet
    unsigned int addCount = 0;
    unsigned int cancelCount = 0;
};

EventLoopSpy* g_spy = nullptr;

void spyAddDelayedCallback(UA_EventLoop*, UA_DelayedCallback* dc)
{
    g_spy->added.push_back(dc);
    ++g_spy->addCount;
}

void spyCancel(UA_EventLoop*)
{
    ++g_spy->cancelCount;
}

class CountingBlock: public AsyncOperationBlock
{
public:
    CountingBlock(AsyncOperations* operations, unsigned int* finished):
        AsyncOperationBlock(operations, this),
        m_finished(finished)
    {}
    virtual void finishInline() override {}
    virtual void finishDeferred(UA_Server*) override { ++*m_finished; }

private:
    unsigned int* m_finished;
};

class AsyncWakeTest: public ::testing::Test
{
protected:
    virtual void SetUp() override
    {
        m_server = UA_Server_new();
        ASSERT_NE(m_server, nullptr);
        m_eventLoop = UA_Server_getConfig(m_server)->eventLoop;
        ASSERT_NE(m_eventLoop, nullptr);
        m_realAdd = m_eventLoop->addDelayedCallback;
        m_realCancel = m_eventLoop->cancel;
        g_spy = &m_spy;
        m_eventLoop->addDelayedCallback = &spyAddDelayedCallback;
        m_eventLoop->cancel = &spyCancel;
        m_operations.reset(new AsyncOperations(m_server));
    }

    virtual void TearDown() override
    {
        m_operations.reset();
        if (m_eventLoop)
        {
            m_eventLoop->addDelayedCallback = m_realAdd;
            m_eventLoop->cancel = m_realCancel;
        }
        g_spy = nullptr;
        if (m_server)
            UA_Server_delete(m_server);
    }

    // A deferred operation whose worker has just completed: what AsyncReadHandle::complete() etc. do.
    void completeOne()
    {
        std::shared_ptr<AsyncOperationBlock> block(new CountingBlock(m_operations.get(), &m_finished));
        m_operations->establishDeferral(block);
        m_operations->push(block);
    }

    // What the EventLoop does at its next iteration: dequeue the delayed callbacks and run them.
    void runDelayedCallbacks()
    {
        std::vector<UA_DelayedCallback*> toRun;
        toRun.swap(m_spy.added);
        for (UA_DelayedCallback* dc : toRun)
            dc->callback(dc->application, dc->context);
    }

    UA_Server* m_server = nullptr;
    UA_EventLoop* m_eventLoop = nullptr;
    void (*m_realAdd)(UA_EventLoop*, UA_DelayedCallback*) = nullptr;
    void (*m_realCancel)(UA_EventLoop*) = nullptr;
    EventLoopSpy m_spy;
    std::unique_ptr<AsyncOperations> m_operations;
    unsigned int m_finished = 0;
};

}

TEST_F(AsyncWakeTest, completionSchedulesWakeAndInterruptsWait)
{
    m_operations->setServing();
    completeOne();

    EXPECT_EQ(m_spy.addCount, 1u);
    EXPECT_EQ(m_spy.cancelCount, 1u);
    ASSERT_EQ(m_spy.added.size(), 1u);
    EXPECT_EQ(m_finished, 0u); // not finished from the worker thread, only from the EventLoop

    runDelayedCallbacks();
    EXPECT_EQ(m_finished, 1u);
}

TEST_F(AsyncWakeTest, completionsCoalesceUntilWakeRuns)
{
    m_operations->setServing();
    completeOne();
    completeOne();
    completeOne();

    EXPECT_EQ(m_spy.addCount, 1u); // one delayed callback queued at a time (it is a single UA_DelayedCallback)
    EXPECT_EQ(m_spy.cancelCount, 1u);

    runDelayedCallbacks();
    EXPECT_EQ(m_finished, 3u); // the single wake-up drains all of them
}

TEST_F(AsyncWakeTest, wakeIsRearmedAfterItRan)
{
    m_operations->setServing();
    completeOne();
    runDelayedCallbacks();
    ASSERT_EQ(m_finished, 1u);

    completeOne();
    EXPECT_EQ(m_spy.addCount, 2u);
    EXPECT_EQ(m_spy.cancelCount, 2u);
    runDelayedCallbacks();
    EXPECT_EQ(m_finished, 2u);
}

TEST_F(AsyncWakeTest, noWakeBeforeServing)
{
    completeOne();

    EXPECT_EQ(m_spy.addCount, 0u);
    EXPECT_EQ(m_spy.cancelCount, 0u);

    m_operations->drain(m_server); // the periodic drain still delivers it
    EXPECT_EQ(m_finished, 1u);
}

TEST_F(AsyncWakeTest, noWakeAfterStopWaking)
{
    m_operations->setServing();
    m_operations->stopWaking();
    completeOne();

    EXPECT_EQ(m_spy.addCount, 0u);
    EXPECT_EQ(m_spy.cancelCount, 0u);

    m_operations->drain(m_server);
    EXPECT_EQ(m_finished, 1u);
}

TEST_F(AsyncWakeTest, noWakeForCompletionAfterClose)
{
    m_operations->setServing();
    std::shared_ptr<AsyncOperationBlock> block(new CountingBlock(m_operations.get(), &m_finished));
    m_operations->establishDeferral(block);

    // shutdown() closes and waits for the operation in flight, as at server stop.
    std::thread stopper([this]{ m_operations->shutdown(); });
    while (!m_operations->isClosed())
        std::this_thread::yield();
    m_operations->push(block); // the worker completes after the close: result dropped, nothing to wake up for
    stopper.join();

    EXPECT_EQ(m_spy.addCount, 0u);
    EXPECT_EQ(m_spy.cancelCount, 0u);
    m_operations->drain(m_server);
    EXPECT_EQ(m_finished, 0u);
}
