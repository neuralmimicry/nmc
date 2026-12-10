#include <iostream>
#include <cassert>
#include <chrono>
#include <thread>

// Mock class for GracePeriodManager
struct GracePeriodManager {
    int heartbeatInterval;
    int gracePeriodDuration;
    int networkPartitionThreshold;
    int hostFailureThreshold;
    
    GracePeriodManager(int hb, int gp, int np, int hf)
        : heartbeatInterval(hb), gracePeriodDuration(gp),
          networkPartitionThreshold(np), hostFailureThreshold(hf) {}
    
    bool isTransientNetworkBlip(int elapsedSeconds) {
        return elapsedSeconds < networkPartitionThreshold;
    }
    
    bool isHostFailure(int elapsedSeconds) {
        return elapsedSeconds >= hostFailureThreshold;
    }
};

void testGracePeriodLogic() {
    GracePeriodManager manager(30, 120, 60, 180);
    
    // Test 1: Transient network blip (within threshold)
    assert(manager.isTransientNetworkBlip(30) == true);
    assert(manager.isTransientNetworkBlip(50) == true);
    assert(manager.isTransientNetworkBlip(60) == false);
    
    // Test 2: Host failure (beyond threshold)
    assert(manager.isHostFailure(179) == false);
    assert(manager.isHostFailure(180) == true);
    
    std::cout << "All unit tests passed." << std::endl;
}

int main() {
    testGracePeriodLogic();
    return 0;
}
