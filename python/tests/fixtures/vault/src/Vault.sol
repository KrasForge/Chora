// SPDX-License-Identifier: MIT
pragma solidity 0.8.28;

// A deliberately broken lending vault and its fixed version, for the tests of chora.bridges.audit_econ.

contract Feed {
    uint256 public price;

    constructor(uint256 p) {
        price = p;
    }

    function set(uint256 p) external {
        price = p;
    }
}

abstract contract Vault {
    struct Position {
        uint256 collateral;
        uint256 debt;
        uint256 started; // block of the auction, plus one
        uint256 top;
    }

    uint256 constant THRESHOLD = 0.8e18;
    Feed public immutable feed;
    uint256 public oracle;
    uint256 public updated;
    uint256 public badDebt;
    Position[] public positions;

    constructor(Feed f) {
        feed = f;
        oracle = f.price();
        updated = block.number;
    }

    function heartbeat() public pure virtual returns (uint256);
    function deviation() public pure virtual returns (uint256);
    function startMultiplier() public pure virtual returns (uint256);
    function endMultiplier() public pure virtual returns (uint256);
    function duration() public pure virtual returns (uint256);

    function open(uint256 collateral, uint256 debt) external {
        require(collateral * oracle / 1e18 * THRESHOLD / 1e18 >= debt, "unhealthy");
        positions.push(Position(collateral, debt, 0, 0));
    }

    function poke() external {
        uint256 p = feed.price();
        uint256 moved = p > oracle ? p - oracle : oracle - p;
        require(block.number >= updated + heartbeat() || moved * 1e18 > deviation() * oracle, "too early");
        oracle = p;
        updated = block.number;
    }

    function start(uint256 id) external {
        Position storage p = positions[id];
        require(p.started == 0 && p.collateral > 0, "no");
        require(p.collateral * oracle / 1e18 * THRESHOLD / 1e18 < p.debt, "healthy");
        p.started = block.number + 1;
        p.top = oracle * startMultiplier() / 1e18;
    }

    function auctionPrice(uint256 id) public view returns (uint256) {
        Position storage p = positions[id];
        uint256 elapsed = block.number + 1 - p.started;
        if (elapsed > duration()) elapsed = duration();
        uint256 bottom = p.top * endMultiplier() / startMultiplier();
        return p.top - (p.top - bottom) * elapsed / duration();
    }

    function take(uint256 id) external {
        Position storage p = positions[id];
        require(p.started != 0 && p.collateral > 0, "no auction");
        uint256 paid = p.collateral * auctionPrice(id) / 1e18;
        if (paid < p.debt) badDebt += p.debt - paid; // nobody covers the rest
        p.collateral = 0;
        p.debt = 0;
    }
}

// The bug: the oracle may be 50 blocks or 10% behind, the auction starts 20% above that old price, and it
// falls to nothing. Each part looks harmless; together they sell the collateral below the debt.
contract LaggingVault is Vault {
    constructor(Feed f) Vault(f) {}

    function heartbeat() public pure override returns (uint256) {
        return 50;
    }

    function deviation() public pure override returns (uint256) {
        return 0.1e18;
    }

    function startMultiplier() public pure override returns (uint256) {
        return 1.2e18;
    }

    function endMultiplier() public pure override returns (uint256) {
        return 0;
    }

    function duration() public pure override returns (uint256) {
        return 60;
    }
}

contract FixedVault is Vault {
    constructor(Feed f) Vault(f) {}

    function heartbeat() public pure override returns (uint256) {
        return 1;
    }

    function deviation() public pure override returns (uint256) {
        return 0;
    }

    function startMultiplier() public pure override returns (uint256) {
        return 1.02e18;
    }

    function endMultiplier() public pure override returns (uint256) {
        return 0.8e18;
    }

    function duration() public pure override returns (uint256) {
        return 20;
    }
}
