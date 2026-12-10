#!/usr/bin/env python3
"""
Unit tests for the RecoveryGracePeriod class.

These tests verify that the grace period logic correctly:
- Tracks heartbeats
- Detects network partitions vs host failures
- Prevents resets during transient network blips
"""

import unittest
import time
from scripts.recovery.grace_period import RecoveryGracePeriod


class TestRecoveryGracePeriod(unittest.TestCase):
    
    def setUp(self):
        """Set up test fixtures."""
        self.grace_period = RecoveryGracePeriod(
            grace_period_seconds=10,
            heartbeat_interval_seconds=2
        )
        
    def test_initial_state(self):
        """Test that the initial state has no heartbeat recorded."""
        status = self.grace_period.check_network_status()
        self.assertEqual(status["status"], "no_heartbeat")
        self.assertFalse(status["is_network_partition"])
        self.assertFalse(status["is_host_failure"])
        
    def test_heartbeat_received(self):
        """Test that a heartbeat is recorded and status is updated."""
        self.grace_period.record_heartbeat()
        status = self.grace_period.check_network_status()
        self.assertEqual(status["status"], "heartbeat_received")
        self.assertFalse(status["is_network_partition"])
        self.assertFalse(status["is_host_failure"])
        
    def test_grace_period_exceeded(self):
        """Test that grace period is exceeded after waiting."""
        self.grace_period.record_heartbeat()
        time.sleep(12)  # Wait longer than grace period
        status = self.grace_period.check_network_status()
        self.assertEqual(status["status"], "grace_period_exceeded")
        self.assertTrue(status["is_network_partition"])
        self.assertFalse(status["is_host_failure"])
        
    def test_should_reset_host(self):
        """Test that reset is not triggered during network partition."""
        self.grace_period.record_heartbeat()
        time.sleep(12)  # Wait longer than grace period
        self.assertFalse(self.grace_period.should_reset_host())
        
    def test_reset_grace_period(self):
        """Test that reset clears the state."""
        self.grace_period.record_heartbeat()
        time.sleep(12)  # Wait longer than grace period
        self.grace_period.reset()
        status = self.grace_period.check_network_status()
        self.assertEqual(status["status"], "no_heartbeat")


if __name__ == '__main__':
    unittest.main()
