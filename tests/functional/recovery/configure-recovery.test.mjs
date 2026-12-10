import { describe, it, assert } from 'vitest';
import { configureRecovery } from '../../../scripts/recovery/configure-recovery.mjs';

describe('Recovery Grace Period Configuration', () => {
  it('should configure recovery with correct parameters', async () => {
    const manager = await configureRecovery();
    
    // Verify configuration
    assert(manager.heartbeatInterval === 30);
    assert(manager.gracePeriodDuration === 120);
    assert(manager.networkPartitionThreshold === 60);
    assert(manager.hostFailureThreshold === 180);
  });

  it('should distinguish between transient network blips and host failures', async () => {
    const manager = await configureRecovery();
    
    // Simulate transient network blip
    const transientBlip = manager.isTransientNetworkBlip(30);
    assert(transientBlip === true);
    
    // Simulate host failure
    const hostFailure = manager.isHostFailure(180);
    assert(hostFailure === true);
  });

  it('should prevent resets for transient network blips', async () => {
    const manager = await configureRecovery();
    
    // Verify that transient blips do not trigger resets
    const resetTriggered = !manager.isTransientNetworkBlip(30);
    assert(resetTriggered === false);
  });
});
