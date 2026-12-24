// SPDX-License-Identifier: MIT
pragma solidity 0.8.28;

import {Feed, LaggingVault} from "../src/Vault.sol";

interface Vm {
    function roll(uint256) external;
}

// Stateless fuzzing with three transactions, up to ten blocks apart, with moves of the market that the
// sweep's volatility makes likely in that time. It does not find the bug.
contract ThreeCallsTest {
    Vm constant vm = Vm(address(uint160(uint256(keccak256("hevm cheat code")))));

    function testFuzz_threeCalls(uint8[3] memory call, uint8[3] memory blocks, uint8[3] memory move) public {
        Feed feed = new Feed(2000e18);
        LaggingVault vault = new LaggingVault(feed);
        vault.open(10e18, 15000e18);
        for (uint256 i; i < 3; ++i) {
            vm.roll(block.number + 1 + blocks[i] % 10);
            feed.set(feed.price() * (900 + uint256(move[i]) % 201) / 1000); // -10% to +10%
            if (call[i] % 3 == 0) try vault.poke() {} catch {}
            if (call[i] % 3 == 1) try vault.start(0) {} catch {}
            if (call[i] % 3 == 2) try vault.take(0) {} catch {}
        }
        require(vault.badDebt() == 0, "bad debt");
    }
}
