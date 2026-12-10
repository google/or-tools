#!/usr/bin/env python3
# Copyright 2010-2025 Google LLC
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import gc
import threading
import time

from absl.testing import absltest

from ortools.util.python import (pybind_solve_interrupter,
                                 pybind_solve_interrupter_testing)


class _ReentrantFinalizer:
    """Touches `parent` on finalization to verify mutex is not held."""

    def __init__(self, parent: pybind_solve_interrupter.PySolveInterrupter) -> None:
        self._parent = parent

    def __del__(self) -> None:
        dummy = pybind_solve_interrupter.PySolveInterrupter()
        self._parent.remove_trigger_target(dummy)


class PybindPySolveInterrupterTest(absltest.TestCase):
    """Test pybind_solve_interrupter.PySolveInterrupter class.

    This tests how pybind_solve_interrupter.PySolveInterrupter is accepted by
    other
    pybind-generated APIs in Python, using pybind_solve_interrupter_testing to do
    so.
    """

    def test_none_interrupter(self) -> None:
        """Test that a `const PySolveInterrupter*` can receive nullptr."""
        # Here IsInterrupted() is a Clif wrapped C++ function that expects a `const
        # PySolveInterrupter*`. It returns None (std::nullopt) for nullptr
        # input.
        self.assertIsNone(pybind_solve_interrupter_testing.IsInterrupted(None))

    def test_untriggered_interrupter(self) -> None:
        """Test that an untriggered interrupter is properly passed."""
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        # Test the getter.
        self.assertFalse(interrupter.interrupted)
        # Test using a Clif wrapped C++ function. We test it is not None to make
        # sure Clif passes a non-null pointer to the C++ code. We thus have to use
        # assertIs() instead of assertFalse().
        self.assertIs(
            pybind_solve_interrupter_testing.IsInterrupted(interrupter), False
        )

    def test_triggered_interrupter(self) -> None:
        """Test that an untriggered interrupter is properly passed."""
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        interrupter.interrupt()
        # Test the getter.
        self.assertTrue(interrupter.interrupted)
        # Test using a Clif wrapped C++ function.
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(interrupter))

    def test_shared_reference(self) -> None:
        """Test that taking a std::shared_ptr<PySolveInterrupter> works."""
        # Create an interrupter and a PySolveInterrupterReference class which
        # constructor takes and std::shared_ptr<PySolveInterrupter>. We expect
        # that only one instance of the C++ PySolveInterrupter will exist here.
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        interrupter_ref = pybind_solve_interrupter_testing.PySolveInterrupterReference(
            interrupter
        )

        # Validate that we have the expected number of references of the shared_ptr
        # hold by PySolveInterrupterReference.
        self.assertEqual(interrupter_ref.use_count, 2)
        self.assertFalse(interrupter_ref.is_interrupted)

        # Triggering the interrupter should be visible the pointed
        # PySolveInterrupter in C++.
        interrupter.interrupt()
        self.assertEqual(interrupter_ref.use_count, 2)
        self.assertTrue(interrupter_ref.is_interrupted)

        # Removing the Python `interrupter` reference should make `interrupter_ref`
        # the only object that holds an std::shared_ptr on the interrupter.
        del interrupter
        self.assertEqual(interrupter_ref.use_count, 1)
        self.assertTrue(interrupter_ref.is_interrupted)

    def test_add_target(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_add_target_triggered_interrupter(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.interrupt()
        source.add_trigger_target(target)
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_remove_existing_target(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        source.remove_trigger_target(target)
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertFalse(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_remove_existing_target_added_twice(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        source.add_trigger_target(target)
        source.remove_trigger_target(target)
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertFalse(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_dead_target(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        del target
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))

    def test_remove_existing_target_twice(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        source.remove_trigger_target(target)
        source.remove_trigger_target(target)
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertFalse(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_remove_non_target(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        source.remove_trigger_target(target)
        source.interrupt()
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(source))
        self.assertFalse(pybind_solve_interrupter_testing.IsInterrupted(target))

    def test_interruption_callback_called_on_interrupt(self) -> None:
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        call_count = 0

        def callback() -> None:
            nonlocal call_count
            call_count += 1

        callback_id = interrupter.add_interruption_callback(callback)
        self.assertEqual(call_count, 0)
        interrupter.interrupt()
        self.assertEqual(call_count, 1)
        interrupter.interrupt()
        self.assertEqual(call_count, 1)
        interrupter.remove_interruption_callback(callback_id)

    def test_interruption_callback_called_when_already_interrupted(self) -> None:
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        interrupter.interrupt()
        call_count = 0

        def callback() -> None:
            nonlocal call_count
            call_count += 1

        callback_id = interrupter.add_interruption_callback(callback)
        self.assertEqual(call_count, 1)
        interrupter.remove_interruption_callback(callback_id)

    def test_remove_interruption_callback_prevents_call(self) -> None:
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        call_count = 0

        def callback() -> None:
            nonlocal call_count
            call_count += 1

        callback_id = interrupter.add_interruption_callback(callback)
        interrupter.remove_interruption_callback(callback_id)
        interrupter.interrupt()
        self.assertEqual(call_count, 0)

    def test_callback_gc_and_sleep_no_deadlock_with_concurrent_interrupt(
        self,
    ) -> None:
        """Verifies releasing GIL/thread state avoids GIL and STW GC deadlocks."""
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        callback_entered = threading.Event()
        call_count = 0

        def callback() -> None:
            nonlocal call_count
            call_count += 1
            callback_entered.set()
            # Yields the GIL in GIL builds and gives the second thread time to block
            # on SolveInterrupter::mutex_ before triggering a Stop-The-World GC pause
            # in free-threaded builds.
            time.sleep(0.05)
            gc.collect()

        callback_id = interrupter.add_interruption_callback(callback)

        def second_interrupter() -> None:
            callback_entered.wait()
            interrupter.interrupt()

        t1 = threading.Thread(target=interrupter.interrupt)
        t2 = threading.Thread(target=second_interrupter)
        t1.start()
        t2.start()
        t1.join()
        t2.join()

        interrupter.remove_interruption_callback(callback_id)
        self.assertTrue(interrupter.interrupted)
        self.assertEqual(call_count, 1)

    def test_callback_gc_and_sleep_no_deadlock_with_add_remove_callback(
        self,
    ) -> None:
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        callback_entered = threading.Event()
        cb1_calls = 0
        cb2_calls = 0

        def cb1() -> None:
            nonlocal cb1_calls
            cb1_calls += 1
            callback_entered.set()
            time.sleep(0.05)
            gc.collect()

        def cb2() -> None:
            nonlocal cb2_calls
            cb2_calls += 1

        cb1_id = interrupter.add_interruption_callback(cb1)

        def add_and_remove_cb2() -> None:
            callback_entered.wait()
            cb2_id = interrupter.add_interruption_callback(cb2)
            interrupter.remove_interruption_callback(cb2_id)

        def remove_cb1() -> None:
            callback_entered.wait()
            interrupter.remove_interruption_callback(cb1_id)

        t1 = threading.Thread(target=interrupter.interrupt)
        t2 = threading.Thread(target=add_and_remove_cb2)
        t3 = threading.Thread(target=remove_cb1)
        t1.start()
        t2.start()
        t3.start()
        t1.join()
        t2.join()
        t3.join()

        self.assertTrue(interrupter.interrupted)
        self.assertEqual(cb1_calls, 1)
        self.assertEqual(cb2_calls, 1)

    def test_callback_gc_and_sleep_no_deadlock_with_trigger_targets(self) -> None:
        source = pybind_solve_interrupter.PySolveInterrupter()
        target = pybind_solve_interrupter.PySolveInterrupter()
        other_target = pybind_solve_interrupter.PySolveInterrupter()
        source.add_trigger_target(target)
        callback_entered = threading.Event()
        call_count = 0

        def callback() -> None:
            nonlocal call_count
            call_count += 1
            callback_entered.set()
            time.sleep(0.05)
            gc.collect()

        callback_id = target.add_interruption_callback(callback)

        def modify_targets() -> None:
            callback_entered.wait()
            source.add_trigger_target(other_target)
            source.remove_trigger_target(other_target)

        t1 = threading.Thread(target=source.interrupt)
        t2 = threading.Thread(target=modify_targets)
        t1.start()
        t2.start()
        t1.join()
        t2.join()

        target.remove_interruption_callback(callback_id)
        self.assertTrue(source.interrupted)
        self.assertTrue(target.interrupted)
        self.assertTrue(other_target.interrupted)
        self.assertEqual(call_count, 1)

    def test_concurrent_add_remove_callbacks_and_interrupt(self) -> None:
        num_workers = 4
        num_iterations = 40

        def worker(
            interrupter: pybind_solve_interrupter.PySolveInterrupter,
            barrier: threading.Barrier,
            errors: list[str],
            errors_lock: threading.Lock,
        ) -> None:
            called = 0
            removed = False
            state_lock = threading.Lock()

            def cb() -> None:
                nonlocal called
                with state_lock:
                    if removed:
                        with errors_lock:
                            errors.append("callback invoked after removal")
                    called += 1

            barrier.wait()
            cb_id = interrupter.add_interruption_callback(cb)
            interrupter.remove_interruption_callback(cb_id)
            with state_lock:
                removed = True
                if called > 1:
                    with errors_lock:
                        errors.append(f"callback invoked {called} times")

        def trigger(
            interrupter: pybind_solve_interrupter.PySolveInterrupter,
            barrier: threading.Barrier,
        ) -> None:
            barrier.wait()
            interrupter.interrupt()

        for _ in range(num_iterations):
            interrupter = pybind_solve_interrupter.PySolveInterrupter()
            barrier = threading.Barrier(num_workers + 1)
            errors: list[str] = []
            errors_lock = threading.Lock()

            threads = [
                threading.Thread(
                    target=worker, args=(interrupter, barrier, errors, errors_lock)
                )
                for _ in range(num_workers)
            ]
            threads.append(
                threading.Thread(target=trigger, args=(interrupter, barrier))
            )
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()

            self.assertEmpty(errors)
            self.assertTrue(interrupter.interrupted)

    def test_concurrent_trigger_targets_and_interrupt(self) -> None:
        num_workers = 4
        num_iterations = 30

        def worker(
            source: pybind_solve_interrupter.PySolveInterrupter,
            barrier: threading.Barrier,
        ) -> None:
            barrier.wait()
            ephemeral = pybind_solve_interrupter.PySolveInterrupter()
            finalizer = _ReentrantFinalizer(source)
            ephemeral.add_interruption_callback(lambda f=finalizer: None)
            source.add_trigger_target(ephemeral)
            del finalizer
            del ephemeral

            kept = pybind_solve_interrupter.PySolveInterrupter()
            source.add_trigger_target(kept)
            source.remove_trigger_target(kept)

        def trigger(
            source: pybind_solve_interrupter.PySolveInterrupter,
            barrier: threading.Barrier,
        ) -> None:
            barrier.wait()
            source.interrupt()

        for _ in range(num_iterations):
            source = pybind_solve_interrupter.PySolveInterrupter()
            barrier = threading.Barrier(num_workers + 1)

            threads = [
                threading.Thread(target=worker, args=(source, barrier))
                for _ in range(num_workers)
            ]
            threads.append(threading.Thread(target=trigger, args=(source, barrier)))
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()

            self.assertTrue(source.interrupted)

    def test_concurrent_shared_references(self) -> None:
        num_workers = 6
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        barrier = threading.Barrier(num_workers)
        errors: list[str] = []
        errors_lock = threading.Lock()

        def worker(worker_idx: int) -> None:
            barrier.wait()
            for _ in range(100):
                ref = pybind_solve_interrupter_testing.PySolveInterrupterReference(
                    interrupter
                )
                if ref.use_count < 2:
                    with errors_lock:
                        errors.append(f"unexpected use_count: {ref.use_count}")
                _ = ref.is_interrupted
                _ = pybind_solve_interrupter_testing.IsInterrupted(interrupter)
                _ = interrupter.interrupted
                if worker_idx == 0:
                    interrupter.interrupt()

        threads = [
            threading.Thread(target=worker, args=(i,)) for i in range(num_workers)
        ]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()

        self.assertEmpty(errors)
        self.assertTrue(interrupter.interrupted)
        self.assertTrue(pybind_solve_interrupter_testing.IsInterrupted(interrupter))


if __name__ == "__main__":
    absltest.main()
