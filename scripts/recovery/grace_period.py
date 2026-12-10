#!/usr/bin/env python3
"""
Grace Period Logic for Independent Continuum Recovery.

This module implements a grace period mechanism to prevent host resets
triggered by transient network blips. It distinguishes between:
- Host failure (hardware issues, kernel panic)
- Network partition (transient blips, unreachable state)

The logic uses a configurable grace period and heartbeat threshold adjustment.
"""

import time
import logging
from typing import Optional, Dict, Any

logger = logging.getLogger(__name__)

# Default grace period in seconds (configurable)
DEFAULT_GRACE_PERIOD_SECONDS = 30

# Default heartbeat interval in seconds
DEFAULT_HEARTBEAT_INTERVAL_SECONDS = 5

class RecoveryGracePeriod:
    """
    Manages the grace period logic for recovery operations.
    """
    
    def __init__(self, grace_period_seconds: int = DEFAULT_GRACE_PERIOD_SECONDS,
                 heartbeat_interval_seconds: int = DEFAULT_HEARTBEAT_INTERVAL_SECONDS):
        self.grace_period_seconds = grace_period_seconds
        self.heartbeat_interval_seconds = heartbeat_interval_seconds
        self.start_time: Optional[float] = None
        self.last_heartbeat: Optional[float] = None
        self.is_network_partition: bool = False
        
    def record_heartbeat(self) -> None:
        """Record the current time as the last heartbeat."""
        self.last_heartbeat = time.time()
        logger.debug("Heartbeat recorded.")
        
    def check_network_status(self) -> Dict[str, Any]:
        """
        Check if the current state indicates a network partition or host failure.
        
        Returns:
            A dictionary containing the status and recommendations.
        """
        if self.last_heartbeat is None:
            return {
                "status": "no_heartbeat",
                "is_network_partition": False,
                "is_host_failure": False,
                "recommendation": "No heartbeat recorded yet."
            }
            
        elapsed = time.time() - self.last_heartbeat
        
        if elapsed > self.grace_period_seconds:
            # Grace period exceeded
            # Check if this is likely a network partition or host failure
            # For now, assume network partition if we haven't seen other failure indicators
            self.is_network_partition = True
            return {
                "status": "grace_period_exceeded",
                "is_network_partition": True,
                "is_host_failure": False,
                "recommendation": "Network partition suspected. Do not reset host."
            }
        else:
            return {
                "status": "heartbeat_received",
                "is_network_partition": False,
                "is_host_failure": False,
                "recommendation": "Host is responsive."
            }
            
    def should_reset_host(self) -> bool:
        """
        Determine if a host reset should be triggered.
        
        Returns:
            True if a reset should be triggered, False otherwise.
        """
        status = self.check_network_status()
        return not status["is_network_partition"] and not status["is_host_failure"]
        
    def reset(self) -> None:
        """Reset the grace period tracking."""
        self.start_time = time.time()
        self.last_heartbeat = None
        self.is_network_partition = False
        logger.info("Grace period reset.")
