# stellar-core v2 (High Performance Prototype)

## TL;DR

This is an experimental branch. While there are significant design changes, there are no user facing protocol
changes, and everything is intended to be "productionizable" within the next year.

We benchmarked this branch on a realistic simulated network, consisting of 90 validators (30 tier 1 orgs) spread
over 4 AWS regions globally: `us-east-1` (N. Virginia), `us-west-2` (Oregon), `eu-central-1` (Frankfurt), and
`ap-southeast-1` (Singapore). On this network, we achieved a sustained load of 10,000 TPS (SAC transfer) with 800 ms blocks.

Four high-level changes account for the speedup over stellar-core today:

1. **Deterministic leader election.** Every validator derives the same leader for each slot, so nomination is removed. Since everyone agrees on the leader, we can
also reduce the workload of non-leader nodes.
2. **Trusting the quorum set to remove redundant work.** We accept that an elected leader can DOS up to one slot. This allows us to speculatively execute TXs before
finishing consensus and externalize values without calling expensive checkValid functions.
3. **Non-protocol pipelining.** We "pipeline" stages within a block, and allow leaders to get a head start on tx set construction for block N + 1 before starting
consensus. Note this is different than earlier pipelining prototypes that did not allow keys to be modified in subsequent ledgers. This design does not put
any new limitations on block contents.
4. **Better parallelism within stages.** Implementation is more parallel for various tasks: tx set decode and `checkValid`, tx set construction, and disk writes.

## How to read this doc/branch

This is a very AI driven project. While I've verified via unit tests, adversarial AI review, and simulation testing, I haven't looked at all the implementation code.
I view this as a POC of the following designs. I have reasonable confidence from my own review that the branch faithfully follows the design I've outlined here and avoids
significant "cheating" (like skipping signature verification), but I have little confidence in the quality of implementation itself.

I would recommend focusing on the high level design and results. In addition to this doc, each PR has more details about the actual changes, as well as simulation
measurements for the individual PR change. I would start with this doc, go to the PR for more info (which should be listed with each design overview), but probably not venture too far into the code itself (AI analysis
of code is ok, but plz don't read this manually!).

At the end, I give some details of my final results. I'm currently working on redoing some simulations to better highlight the individual contributions of certain features now that I know what the finish line looks like.
That being said, not all improvements show up in the top line simulation results. For example, erasure coding on its own shows little overall improvement (I believe
Graydon saw a similar result when he tried it earlier this year). However, it's absolutely essential for larger network topologies, as otherwise leader nodes become
bandwidth bound.

This is just meant to start a conversation on what to build, so take it with a grain of salt and ask me any questions you might have.

## Fault Model and System Assumptions

SCP's core safety assumptions are unchanged: quorums intersect, and faulty nodes are not v-blocking for any honest node. On top of that baseline, this branch changes three assumptions and depends on four features that are not yet implemented.

### Changes to safety and liveness assumptions

**1. A Byzantine leader may DoS a single slot, but cannot fork or halt the network.**
This is already possible on `master`. [CAP-0083](https://github.com/stellar/stellar-protocol/blob/master/core/cap-0083.md) (protocol 28) added parallel tx-set download: validators start balloting before they hold the tx set and vote to drop it if it does not arrive in time. A Byzantine leader can therefore broadcast a tx-set hash, never distribute the body, and force the network to externalize an empty ledger after a timeout. The CAP accepts this, on the grounds that the attacker must win leader election and that the dropped value carries its signature. (At the merge base this is behind `EXPERIMENTAL_PARALLEL_TX_SET_DOWNLOAD`, off by default pending a gradual rollout.)

This branch builds on that assumption. Validators vote without running `checkValid` and execute speculatively, so a Byzantine leader has a second way to waste its slot: distribute an invalid tx set, which externalizes and closes the ledger empty. This does cost the network more than the withhold case. Instead of waiting out a timeout, every validator downloads, decodes and validates the bad set. But that work is bounded by the same tx-set limits and metering as a valid set, so in practice it is no different from the attack model already accepted today.

The outcome is still one lost slot. The ballot protocol is unchanged and the apply-time verdict is deterministic, so an invalid set cannot fork the network. The leader forfeits its term after a timeout or an empty close, so it cannot halt the network and is bounded to its share of slots. Every invalid set is signed by its leader and retained in history.

**2. Only `EXTERNALIZE` messages must be sent outside a validator's transitive quorum set.**
A validator owes nodes outside its transitive quorum set the outcome of a slot (`EXTERNALIZE` and the tx set it names) and nothing else. In-flight consensus messages and raw transaction flooding are not shared.

This does not affect the auditability of the network: `EXTERNALIZE` messages are signed SCP votes, and a node still externalizes only on a quorum of them under its own slices. Flooded transactions and intermediate SCP traffic would not be actionable for a watcher even if it received them, since no quorum slice depends on it. This filter is **not yet implemented**: the overlay still sends every SCP message to every peer, and the benchmarks ran without non-quorum peers.

**3. Landing a transaction is the submitter's responsibility, not the network's.**
Today an RPC node submits a transaction once, and the network takes it from there: every validator receives a copy, validates it, holds it in its queue, and keeps trying to include it ledger after ledger. That duplication of work across all validators is expensive and mostly wasted.

On this branch a transaction goes only to the upcoming leaders, and validators keep no durable copy. The submitting node holds the transaction and re-sends it when it sees that the transaction was not included, which it can do just as well. Solana works this way: it has no mempool, transactions are forwarded to the current and upcoming leaders, and [retrying is left to the RPC node and the application](https://solana.com/docs/advanced/retry), which rebroadcast until the transaction lands or its blockhash expires.

In theory this can raise end-to-end latency for a transaction that misses a block, since it waits for the submitter to notice and retry. Removing the responsibility from validators frees enough of their resources to lower the block time for everyone, which more than makes up for it.

### Assumed Features, not yet implemented

**1. Deterministic, unbiasable network-wide leader election.**
Leader rounds, multi-ledger terms, targeted tx routing, and coded tx-set relays all assume validators derive the same leader schedule from an agreed tier-1 set and an unbiasable seed. The current stub sorts the transitive quorum by `SHA256(previousLedgerHash || nodeID)`. That only agrees network-wide when all validators share one static quorum configuration, its membership is whatever appears in reachable quorum sets, and an incumbent leader can grind the seed.

Safety does not depend on schedule agreement; disagreement only burns ballot rounds. Liveness and the single-slot DoS bound *do* depend on an unbiasable election so a faulty leader cannot keep re-electing itself. Since election runs once per slot or term rather than per transaction, swapping in a real election does not materially change steady-state throughput.

**2. Peer discovery.**
We assume tier 1 is fully connected: every tier-1 validator holds a direct, identity-authenticated QUIC connection to every other. The prototype gets there by hardcoding peer IPs; it has no robust peer discovery or mesh maintenance yet. This is not particularly challenging. A prototype already exists in a PR against master;
it just has not been ported to v2.

**3. Overlay process for watchers.**
The prototype only supports tier-1 validators. We envision two overlay processes: one for quorum members, which is peer-to-peer and is what is implemented today, and one for non-quorum members, which looks more like a traditional client-server service. This is where the `EXTERNALIZE`-only rule above would be enforced. The split should give both performance and security gains, but it needs more design and measurement work.

**4. Non-performance safety features.**
Some safety logic has not been implemented. We have thought through security for each proposed design and have a path for each, but have not built all of it. This applies only to safety features we do not expect to affect performance. Anything that does, such as validity checking and signature verification, is implemented in full.

### What Did Not Change

While there are significant changes to the codebase, we tried not to "cheat" and remove safety mechanisms that hurt performance. Here are a few key performance
related issues that are the same as master that are worth highlighting:

- **Ballot protocol and externalization:** Everything after nomination is the same as before.
- **Persistence of consensus state:** Core still persists local SCP state durably before broadcasting statements to prevent equivocation on restart.
- **Transaction execution and invariants:** We kept the invariants, unit tests (with minor interface changes), and observable state the same for all TX execution.
- **Tx-set validity rules:** `TxSetFrame::checkValid` enforces the exact same rules (signatures, sequence numbers, fees, surge pricing, lane/resource limits,
canonical ordering, one tx per source account). We changed where we call checkValid, but its functionality is the same.
- **Ledger close durability:** No fsync, SQL commit, or SQLite durability setting was relaxed (`src/database/Database.cpp` only removes obsolete C++ overlay/peer tables).

## 1. Deterministic Leader Election

We assume a function `leader(slot, round)` that every validator computes on its own, with the same result, before the slot starts, and that no validator can bias. That function is [not built yet](#assumed-features-not-yet-implemented). The prototype uses a stand-in (`src/herder/LeaderSchedule.cpp`): it sorts the validators of the transitive quorum by `SHA256(seed || nodeID)`, where the seed is the hash of an earlier ledger, and round `r` of the slot is led by entry `(r - 1) mod n` of that order.

### Removing nomination

On `master`, a slot runs two protocols in sequence. Nomination comes first, and its purpose is to hand the ballot protocol a single candidate value. It
exists because no validator knows in advance whose tx set to use: every validator builds a tx set, each picks a leader for the round from its own quorum set,
and rounds of federated voting are spent converging on one leader's value. The ballot protocol then commits that value.

When every validator already knows the leader, nomination has nothing left to decide. `NominationProtocol` is removed ([#5495](https://github.com/stellar/stellar-core/pull/5495)) and a slot starts in the ballot protocol. The leader builds the only tx set ([#5459](https://github.com/stellar/stellar-core/pull/5459)) and we immediately begin balloting on the value.

This has two direct benefits:

- **Consensus takes 5 message delays instead of 7.** This is beneficial for reducing latency. However, with this design (where execution occurs concurrently
with consensus), consensus latency is actually not much of a bottleneck. 7 message delays did have some block time impact, but with 5 message delays we finish before execution,
so further optimization would not be useful without optimizing execution further.
- **One tx set is built per ledger instead of one per validator.** On `master`, every validator builds a tx set at every trigger, and all but the nomination leader's
are thrown away. Here only a leader candidate builds one. This is a significant gain, as TX set construction itself is expensive, as well as TX queue maintenance. This
reduces work per-block and means that only a small number of nodes need to maintain a short-lived queue (see [Sending transactions directly to the leader](#sending-transactions-directly-to-the-leader)).

#### Safety Considerations

The leader election algorithm does not pick a single leader, but produces an ordered list of leader candidates for a given slot. We still allow ballot timeouts, at which
point we start a new ballot phase with the next leader in the list. To defend against slow or down leaders, we do "preparations" for the first x nodes in the
leader list, as in x nodes will maintain TX queues and build a TX set for a given slot. This is a config setting in the branch, which we have set to 2 for these tests.
If we experience 2 ballot timeouts in a row, we still fall back to a third leader. This leader will have no TX queue or TX set prepared, so it will ballot a skip value or empty set to unstick the block.

It seems like allowing more skip values/empty ledgers to improve latency is a reasonable tradeoff. As block times decrease, the cost of a skipped ledger becomes smaller
and is almost identical to today's nomination timeout in practice. While it seems premature to remove timeouts entirely at this point, it might be worth
considering with short block times. This is what Solana has done with the transition to 200 ms blocks.

### Sending transactions directly to the leader

Today, a submitted transaction is flooded to the whole network, including watchers. Whenever a validator receives a new TX, they validate it, add it to their TX queue,
trim the TX queue (which is relatively expensive), then advertise that TX's hash to every peer (`FLOOD_ADVERT`). If a peer does not have the TX, it responds with a `FLOOD_DEMAND`, and the validator
sends the TX to that peer.

This is very expensive. It is likely that a validator will either transmit or receive a redundant advertisement from every peer for each TX. Most tier 1 validators
are not leaders, at which point they throw away their maintained queue and redundantly receive every TX again in the form of the leader's TX set. Watcher nodes
are even worse, as they cannot be leaders at all.

With the leader known, only the validators about to build a tx set need a transaction ahead of time. We implement a simple flooding algorithm:

```text
TX received
     |
     v
[1] Basic validity check --------------- fails --> drop the TX
     | passes
     v
[2] Is this node a leader candidate? --- yes ----> add the TX to its TX queue, run TX queue checks
     | no
     v
[3] Is it directly connected to
    a leader candidate? ---------------- yes ----> send the TX to all leader candidates
     | no
     v
[4] Is it connected to a member
    of its quorum set? ----------------- yes ----> send the TX to a quorum set member
     | no
     v
[5] Flood the TX to all peers
```

The basic validity check in step 1 is a bit weaker than the `checkValid` we have today, since there are no TX queue checks.

By reasoning only about our qset, elected leader, and local connections, we can create an efficient routing algorithm. Whenever a tier 1 node receives a TX, it is
validated to prevent spam, then forwarded directly to the leader (step 2 and 3). If the TX is received by a watcher node, it forwards it to tier 1 (step 4). If a watcher is distant
from tier 1, it sends to all peers with the hope of landing at a watcher who is connected to tier 1 (step 5).

This algorithm efficiently routes TXs to the leader via the shortest path possible, but does not DOS the leader. In Solana's architecture, all nodes connect directly to
the leader. This means the leader must be able to handle significant inbound network load, but also opens it to DOS via floods of invalid TX spam. This architecture
allows all of tier 1 to process incoming TXs and do basic validity checking, while still quickly routing to leaders without significant topology changes.

Note that we still use today's TX advertisement logic, such that "sending" a TX to a peer involves advertising the hash first and only sending the TX body if the peer
responds with a `FLOOD_DEMAND`.

### Pushing the tx set instead of pulling it

Today, tx sets are pulled. A validator learns a tx set's hash from an SCP message, asks a peer for the body, and waits for the reply, trying another peer if the first does not have it. Every validator pays at least one request round trip before it can vote, and it cannot send the request until the SCP message has arrived.

With a deterministic leader election, the leader knows its qset will need its TX set, without them having to explicitly advertise it. This allows us to optimize
TX set dissemination within tier 1 via an optimistic push. Watcher nodes still use the pull method, but this is fine, since they are not in the hot path of
consensus.

#### Erasure-coded push to quorum members

The leader pushes its tx set to the other validators as soon as it is built, even before consensus begins. There were three optimizations to make this possible for large
networks:
 - Initial PR, where leaders pushed full TX sets: [#5497](https://github.com/stellar/stellar-core/pull/5497)
 - Compression PR, where leaders compressed TX set bytes before transmitting to rest of tier 1: [#5459](https://github.com/stellar/stellar-core/pull/5459)
 - Erasure coded PR. Instead of the leader transmitting the full set to every validator, we erasure code the compressed bytes and transmit the pieces through relays, with the relay layout derived from the leader election. Each piece goes leader, then relay, then validator: [#5506](https://github.com/stellar/stellar-core/pull/5506)

Erasure coding allows us to spread bandwidth utilization more evenly across the network with large tier 1 sets and reduce overall latency. Future work may involve
latency aware relay paths, which is what Solana does with their "neighborhood" concept in Turbine.

##### Safety Concerns

Because we know who the leader is, and because we accept that a malicious leader can DOS a slot, there's no added risk in this optimistic push. The relay layout is
limited to just transitive qset members. Watcher nodes are never involved in transmitting tier 1 information, reducing eclipse danger. Even if we have byzantine transitive
qset peers, erasure coding gives us liveness against eclipse attacks, slow peers, and offline peers.


#### Externalize-only pull for watchers (not yet implemented)

The eager push described above is only for tier 1; watchers do not receive TX sets by the same mechanism. If a node does not receive the eager TX set, after some timeout
it will request the TX set from its peers.

We envision a second overlay process, separate from the peer-to-peer one that quorum members use among themselves. It works like a traditional web server: a tier-1 organization is the server, and many watchers are its clients. Clients request the `EXTERNALIZE` messages and the tx sets they name from the server and pull them, after the fact and at a slower cadence than consensus. This is the [`EXTERNALIZE`-only assumption](#changes-to-safety-and-liveness-assumptions) above, and it is listed under [assumed features](#assumed-features-not-yet-implemented).

Because the second process only reads the outcome of consensus, it does not have to run next to the validator. It could one day be a separate box, scaled and protected like any other public-facing service, with the validator's own overlay reachable only by its quorum. This improves not only the safety, but also the performance of the
network. Non-quorum overlay DOS attacks are our most common AI found vulnerability. This design sandboxes non-quorum overlay entirely, greatly reducing the impact of this
bug class.

##### Performance Analysis

While this experimentation did not include watchers, I speculate that the latency of watchers receiving TX sets may not significantly impact e2e latency observed by
RPC nodes. As we will highlight more in the pipelining section, validators do significantly more work than watcher nodes, such as consensus, TX queue maintenance,
flooding to watchers and other tier 1s, history publishing, etc. Watchers only need to receive a payload from a single tier 1, vs. a tier 1 node which needs to receive
many consensus messages from a blocking set. It's possible that RPCs connected to a local tier 1 may not experience much relative latency at all, compared to a tier 1
node processing global traffic.

Even if watchers lag 500 ms, the impact is much less than if we added an additional 500ms
to overall block time. This might even encourage folks to run tier 1 validators, since they could give their RPC nodes TX sets faster :).

We've also talked a lot about lightweight watchers that only apply a subset of TXs. If this does happen, whatever we lose in latency from TX set fetching, we gain
from faster TX set execution.

## 2. Trusting the Quorum Set to Remove Redundant Work

Under [assumption 1](#changes-to-safety-and-liveness-assumptions), an elected leader can waste its own slot and nothing more. Once we accept that, a validator no longer has to prove that a leader's tx set is valid before acting on it. We use this in two places: `checkValid` moves out of consensus, and execution starts before consensus finishes.

### Removing `checkValid` from consensus

Today, a validator fetches the leader's tx set and must validate it before it can continue with consensus. `checkValid` checks every transaction in the set against ledger state (signatures, sequence numbers, fees and balances) along with the set-level limits and ordering rules, and the validator does not vote until it passes. This is expensive, and it sits in the latency hot path of consensus: every validator pays for it on every ledger, between receiving the set and casting its first vote.

On this branch a validator skips most tx set validation before voting ([#5498](https://github.com/stellar/stellar-core/pull/5498)). It only checks what is trivially cheap: that the set is well-formed XDR, that it is within the size limit, and that it is within the operation limits. It then votes on the set on that basic validity alone.

The full `checkValid` runs during the apply stage instead, as the first step of executing the ledger. Its rules are unchanged.

If apply finds that the tx set is invalid, the result is a **null ledger**. A null ledger is not the same as an empty ledger or skip value. The tx set that was proposed is still the one that is externalized: it's in the ledger header, and it is written to history and emitted in meta like any other. What changes is the product of the ledger, which is the same as an empty ledger's. No transaction is executed, no fees are charged, no sequence numbers advance, and the results are empty. Keeping the invalid set on record means every validator, and anyone who replays the ledger later, reads the same bytes and reaches the same verdict via apply-time checkValid.

#### Safety Considerations

There is no divergence risk. `checkValid` is deterministic, so every well-behaved validator reaches the same conclusion about an invalid tx set and produces the same null ledger. This depends on `checkValid` staying deterministic, which is already a requirement today. A bug that makes validators disagree in `checkValid` can halt or fork the network on `master` anyway, so this represents no novel risk.

What changes is which of the two a disagreement causes. On `master`, a disagreement in a set-level rule (ordering, surge pricing, limits) happens before the vote. The validators that reject the set refuse to vote for it, and consensus stalls. Here the same disagreement happens after the set has externalized. Some validators produce a null ledger and the others apply the set, so their ledgers diverge.
This may slightly increase the danger of `checkValid` non-determinism, though in practice both issues are bad and can cause forks and halts.

A null ledger cannot be used to DOS history archives or `checkValid` itself. A validator still checks XDR validity and size before it votes, so an invalid set that externalizes is well-formed and no larger than a valid one. Validation and history recording cost should
not exceed that of a valid TX set.

Because everything is recorded, it is easy to assign blame. The invalid set is in history, and the value that externalized it carries the leader's signature, so anyone can identify the malicious or corrupted leader after the fact.

The leader election algorithm may include a "cool off" function, where a node that misbehaves is deprioritized, or is not eligible to lead at all, for some period of time. This limits how much one node can DOS the network, and gives human operators time to change their quorum sets against the attacker.

### Optimistic execution

Taking this one step further, we can execute a tx set optimistically, before consensus on it finishes ([#5498](https://github.com/stellar/stellar-core/pull/5498)). A validator starts executing the leader's tx set as soon as it votes for it, and consensus runs alongside. If that set externalizes, the work is already done and only the commit is left.

With deterministic leader election we have higher confidence than SCP gives us today that the tx set we receive will be the one that wins, because every validator already agrees on who the leader is.

`checkValid` is still the first step of this speculative execution. Any limit violation that could DOS us is caught there, before any transaction runs, and we exit early with the tx set marked invalid.

The most likely reason for a tx set to be thrown out is that a blocking set of validators does not receive it in time, so the round times out and the second leader candidate's tx set wins instead. To handle this we stop early. Consensus keeps running while we execute, so if we end up externalizing the second candidate for a slot, we immediately throw away the results of executing the first and start executing the second. Execution touches no durable state until the commit, so the discarded work leaves no trace.

We did extra work in that case, but it is not a true DOS. The second candidate's tx set did not exist until later, so the cores that executed the first one would have been idle anyway.

#### Safety Considerations

Equivocation is immediately obvious. A leader that sends different tx sets to different validators has signed two values for the same slot, and can be handled with the same temporary ban, or "cool off", as in the `checkValid` case above.

A sophisticated attacker, or just a slow leader, would not equivocate. It would send its tx set in a timely manner to only a subset of the quorum. In this case the network does slow down: we must wait out the timeout before the second candidate takes over, and we get no early-execution benefit either.

We might need some sort of heuristic that deprioritizes slow nodes as leaders, in addition to nodes that are obviously Byzantine or unresponsive. This is more challenging, and is left as an exercise for the designer of the actual leader election algorithm.

Even without a heuristic, we can limit how often a slow or Byzantine node causes a slow block by having its tx set lose to the second candidate's. A leader that closes its ledger keeps leading for several ledgers in a row, and one that loses to the second candidate gives up the rest of its term, so such a node is first in line less often (see [leader terms](#leader-terms) in the pipelining section).

## 3. "Non-protocol Pipelining"

At this point, we have multiple "stages" of a block (not to be confused with Soroban stages, sorry), happening in parallel, namely consensus, tx flooding, and checkValid/execution.

The key observation is that the leader node must do more work than non-leaders in the blocking path of consensus, namely tx queue
maintenance and TX set production. This is expensive. The larger TX sets become, and the more intelligently we attempt to pack these
TX sets wrt limits, the more expensive the leader's work becomes.

However, because we start executing TX sets immediately after receiving them, the leader has a distinct execution latency advantage.
We will use this to "pipeline" tx set construction work, effectively amortizing it away.

Note this is a very different form of pipelining than we've experimented with before. The older pipelining experiment applied ledger
n - 1 while doing consensus on ledger n. This significantly increases e2e TX latency, as a TX must wait two blocks to be finalized.
It also means that a key cannot be modified in subsequent ledgers.

I think our earlier analysis of block times did not take into account just how expensive tx set creation is for significantly large
tx sets. For this reason, I think protocol based pipelining (my term for the prior experiment) is fundamentally flawed and reduces performance possible overall.

### Diagram of the stages of a block

How to read the diagrams: time runs left to right, and each row shows the work done for one ledger. A bar drawn with `=====` is on the critical path: the next ledger cannot start until it finishes, so making it longer makes the block time longer. A bar drawn with `.....` runs in the background at the same time as the `=====` bars above or below it, and does not add to the block time as long as it finishes before its corresponding critical "blocking" task.

#### stellar-core v1

Today, we only have effectively one ledger in flight. We don't start building the TX set for ledger N until the trigger timer for that
ledger fires. After the build, we send and validate the TX set.

**Key observation:** We do currently have background TX set fetching, where nomination and up to the vote to prepare do not require the TX set. However, a validator must still receive and validate the TX set before it votes to commit, and we still have significant bottlenecks. First, consensus still blocks on tx set build, which starts when the block timer fires. Next, tx set dissemination
and checkValid are still so expensive that we are latency bound on checkValid, not consensus, even with parallel processing. Also note that
all nodes must maintain TX queues and do tx set construction work, even if they are not going to be leader.

In the diagram, `prepare` and `commit vote` are the two halves of the ballot. The gap between them is the commit vote waiting for the tx set to be fetched and to pass `checkValid`.

```text
            trigger N                                              externalize N                         trigger N+1
            |                                                      |                                     |
ledger N    |= build =|= nominate =|= prepare =|   |= commit vote =|= checkValid =|= execute =|= commit =|
                      |= fetch set =|= checkValid =|
ledger N+1                                                                                               |= build ...
```

#### stellar-core v2

Two ledgers are in progress at any moment: one going through consensus, execution and commit, and the next one being built by its leader.

- While ledger `N` is in consensus, the leader of `N+1` selects candidate transactions for `N+1`.
- While `N` commits, that leader finalizes the tx set (as in, checks whether execution of `N` has invalidated any TXs).
- Once `N` has committed, the leader pushes the set, and consensus on `N+1` starts at the next trigger.

The only work left on the critical path of a block is consensus and the commit. Building the tx set, `checkValid` and execution all run alongside them. `checkValid` no longer comes before consensus: validators vote as soon as they hold the set, and `checkValid` runs with execution, during consensus. A set that fails it produces a null ledger.

The leader and the other validators are drawn separately, on the same time axis.

Leader, over its first two slots:

Ledger `N-1` is this validator's first slot as leader. Nothing was prepared ahead of time, and it had no head start on executing `N-2`, so it commits `N-2` no sooner than anyone else and has no slack before the trigger. At trigger `N-1` it still has to build the whole tx set and push it, and both are on the critical path (`=====`): consensus on `N-1` cannot start until the other validators hold the set. Ledger `N` is its second slot in a row. Its tx set was selected during consensus on `N-1` and finalized during commit `N-1`, so by the time `N-1` has committed only the push is left, and it happens before trigger `N`. From the second slot on, the cost of building is amortized into the previous ledger.

```text
            trigger N-1                                    ext. N-1                        trigger N               ext. N
            |                                              |                               |                       |
ledger N-1  |= build =|= push set =|= consensus ===========|= commit =========|
                      |. checkValid, execute .|
ledger N                           |. select candidate txs |. finalize tx set |. push set .|= consensus ===========|
                                                                              |. checkValid, execute .|
ledger N+1                                                                                 |. select candidate txs |
```

The first slot is drawn for a leader that takes over without warning, for example after a timeout. At a scheduled term boundary the incoming leader is known one ledger ahead, and the prototype lets it start selecting early as well.

Every other validator:

```text
            trigger N-1                                    ext. N-1                        trigger N               ext. N
            |                                              |                               |                       |
ledger N-1            |= fetch set |= consensus ===========|= commit =========|
                                   |. checkValid, execute .|
ledger N                                                                      |. fetch set |= consensus ===========|
                                                                                           |. checkValid, execute .|
```

A validator must still hold set `N` before it votes on `N`, as on `master`. However, because the leader can produce it faster, we can now also receive it faster. The leader pushes the set as soon as it is finalized, shortly before trigger `N`, so the fetch runs at the end of ledger `N-1`'s interval, after `N-1` commits and before consensus starts for `N`.

**Key Insight: Leveraging leader's "latency advantage"**

The leader has a head start on execution. It hands set `N` to its apply thread as soon as the set is finalized, so its `checkValid, execute` bar starts while the others are still fetching. Another validator starts executing when it casts its first vote for `N`, which needs both the set and the leader's proposal. The head start is the push and fetch time plus any wait for the trigger. This
head start allows the leader to finish commit early, thus it can construct and maybe even start to transmit the TX set while non-leaders
are still committing.

#### Thread Map

Crucially, stages have different resource bounds. Consensus is network bound, checkValid/execution is bound to parallel CPU cores, and commit is disk bound. We can leverage this to have high levels of parallelism with little effective thread contention.


| Thread | Before trigger `N` (after `N-1` commits) | Consensus `N` (trigger `N` to externalize `N`) | Commit `N` (externalize `N` onward) |
|---|---|---|---|
| Overlay process | Leader: compress set `N`, persist it, push it as coded pieces.<br><br>Others: fetch set `N`, that is, rebuild it from the first pieces to arrive and persist it. | Relay SCP messages. A validator that does not hold set `N` yet **finishes fetching it.** | Continue flooding tx traffic. |
| Main | Leader: patch `previousLedgerHash` into the finalized tx set `N` and hand it to the overlay. | Leader: **propose set `N` and vote.**<br><br>Others: **check the value (signature, close time, upgrades, previous hash) and vote**, once they hold the set and without waiting for `checkValid`. | Leader of `N+1`: finalize tx set `N+1` on `N`'s executed state. |
| Apply thread | Leader: start executing `N` speculatively.<br><br>Others: idle. | Leader: keep executing `N` speculatively; it is already under way.<br><br>Others: start executing `N` speculatively. | **Commit `N`.** |
| Apply workers | Leader: decode set `N` and start `checkValid` on it.<br><br>Others: idle. | Decode set `N` and run `checkValid` on it; Soroban transactions of `N`. | **Parallel state and disk updates for `N`.** |
| Build workers (could be a distinct pool or borrow from the apply worker threads) | Idle | Leader of `N+1`: select and pre-validate candidate transactions for tx set `N+1`. | Idle |

### Implementation

#### Leader terms

The pipeline only accelerates ledger N + 1 if the leader of N + 1 finishes N early via leader advantage. Thus, the leader does not change every ledger. Our leader election algorithm elects a node to be leader for up to x ledgers in a row ([#5502](https://github.com/stellar/stellar-core/pull/5502)). x is configurable (we've arbitrarily picked 5 for this test). Note that this is a trivial adjustment to the leader election algorithm and requires no significant changes.

Within a term, the leader's first slot pays the full cost of building a tx set, and every slot after it is pipelined, as in the diagram above.

##### Safety Considerations

A leader keeps its term only while it behaves. If its slot times out, or the value it proposed turns out invalid and produces a null ledger, it automatically loses the rest of its slots, and the next candidate takes over. It can also be deprioritized for future slots, using the same "cool off" idea as in section 2.

This maintains our assumption that a node can only DOS one slot, and not its entire run of leadership slots. A longer term gives a faulty leader more slots it could have had, but it still only gets to waste the first one.

#### Early tx set selection and finalization

With a term in place, the leader builds the tx set for ledger `N+1` in two steps that overlap with ledger `N` ([#5505](https://github.com/stellar/stellar-core/pull/5505), [#5511](https://github.com/stellar/stellar-core/pull/5511)):

1. **Select TXs for `N+1` during `N`.** The leader picks candidate transactions for `N+1` from its queue on background threads while `N` runs consensus and is applied. `N` has not been committed yet, so the leader cannot check candidates against `N`'s real result. Instead, we use the state from `N-1` and the tx set from `N` to make educated guesses
for TXs that will be valid. These heuristics can be tweaked, but in the experiment I use the following:
   - **Omit obviously applied TXs.** Any TX hash already in `N`'s set is not a candidate for `N+1`.
   - **Assume sequence number consumption.** A transaction consumes its sequence number whether it succeeds or fails, so each source account in `N`'s set is assumed to end at the highest sequence number the set uses for it.
   - **Fees.** Each fee-paying account in `N`'s set is assumed to be charged the full fee its transactions bid. That is an upper bound on what `N` really charges, so the balance used for the check is never too high.

   The prediction covers accounts only. It does not guess at anything else `N` changes, such as a payment that drains an account or a contract's state. That is what the finalization step is for.
2. **Finalization, while `N` commits.** Once `N` has externalized, the leader checks every selected transaction against the state `N`'s execution actually produced, drops any that are no longer valid, tops the set up with transactions that arrived in the meantime, and serializes it.

When `N` finishes committing, the only thing left is to stamp the set with `N`'s ledger hash and push it. This is the `select candidate txs` and `finalize tx set` pair in the diagram. None of the early work is trusted. Every validator, the leader included, still runs `checkValid` on the final set at apply. If `N` closes with a different value than the leader expected, the leader throws the early work away and builds from scratch.

**Performance gains.** The work that early selection takes off the critical path is primarily signature verification, which warms the signature cache, and the work of decoding candidates and packing them into a tx set. The finalization step is still expensive. We re-validate every selected transaction and add the ones that arrived after the selection. But it hits the warm cache and starts from a tx set that is mostly packed, which still represents a lot of savings. In one run at 8,000 TPS, the signature checks done inside the leader's build fell by about 93%, and the leader's effective cost to create the TX set fell by about 33%.

##### Impact on end-to-end latency

We pick tx sets earlier than we do today. The contents of `N+1` are mostly decided before `N` commits, which is before an RPC node would hear the result of `N`. A client that waits to see `N` before submitting its next transaction will usually miss `N+1` and land in `N+2`.

This is not as bad as protocol-level pipelining. There is no guard against submitting back-to-back transactions, and nothing stops a transaction from touching state that the previous ledger changed. A transaction that arrives in time is included. It is just that the window for arriving in time is smaller.

The exact impact will need to be measured. My hunch is that the improved block time makes missing a block less of an issue: waiting one extra short block costs less than the time we save on every block.

#### Leader head start on execution

The leader starts executing its own tx set as soon as it has built it, before the trigger and while the other validators are still receiving the set ([#5505](https://github.com/stellar/stellar-core/pull/5505)). This is the latency advantage that pays for the leader's extra work in the pipeline.

There is really no issue here. One of two things happens:

- The leader's slot times out and the network moves to the second candidate. We were going to wait for that timeout anyway, and the leader stops its execution early and discards it, exactly as in [optimistic execution](#optimistic-execution).
- The leader's tx set externalizes, and it applies its own block, which it built itself and knows is valid.

## 4. Better Parallelism Within Stages (and general optimizations)

Sections 1-3 are fairly significant design changes. While I think they're all justified, they change the shape of stellar-core quite a bit and come with some tradeoffs. This
section includes some non-controversial improvements that don't change high level designs, but optimize specific pieces. There are many small optimizations scattered
throughout this branch, but this section includes some description of the biggest ticket items.

### Parallel disk writes at commit

Commit is the only disk-bound stage. Today, the entries a ledger changes are written to the top level of the bucket list as a single sorted file. One thread sorts the entries, merges them with the previous ledger's, hashes the result and persists it. This is very inefficient, since Soroban already executes TXs in parallel while respecting
read-write conflicts. Here, we extend parallel execution to parallel disk commits.

First, we change the hash function of just the top-most bucket to be a commutative hash (`LtHash16`, [#5510](https://github.com/stellar/stellar-core/pull/5510)). Unlike the hash function used today, the order
in which individual entries are fed to the hash function does not change the result. We leverage this property and split the top level bucket into shards by key. Each shard is sorted, persisted, merged and hashed on its own thread, all at the same time. Because the hash function is commutative, the number of bucket shards used does not affect the hash.
This means we can set the level of parallelism as a config flag, instead of fixing it in the protocol.

All buckets below the top level remain unchanged. After every ledger, a background thread merges the top level shards into a single sorted file, byte for byte the file we write today. That file is what gets merged
into the next level, where sha256 takes over again, and what is written to history snapshots. From a protocol perspective, the top level buckets (curr and snap) have a new hash function, but are still consistently
represented via a single file. The sharding is an implementation specific optimization.

#### Safety Considerations

While this is a protocol change, it should not be visible to most users. `LtHash16` is less mature than `sha256`, but the danger from exploitation seems minimal. So long as it is deterministic and does not introduce
a fork, any sort of hash based attack seems very unlikely to be possible in practice, even if a flaw was found in the hash function.

### Parallel tx set decode

Before a validator can run `checkValid` on a tx set, it has to rebuild the set from its wire bytes into transactions in memory. That was done on one thread. It is now done across cores, one group of transactions per task ([#5511](https://github.com/stellar/stellar-core/pull/5511)). There's no thread contention concern, as this pool is used immediately after decode for parallel checkValid anyway. This represented about a 75% speedup of this step in testing (16 core).

### Overlay in its own process

Networking no longer runs inside core. A separate overlay process owns the peer connections, message de-duplication, tx set compression, the leaders' TX queue, and persisting tx sets to disk, and talks to core over a local socket ([#5147](https://github.com/stellar/stellar-core/pull/5147), [#5450](https://github.com/stellar/stellar-core/pull/5450)). Core's main thread, which runs consensus, no longer spends time on any of it.

Each peer connection also carries consensus messages, tx sets and transactions on three separate streams with strict priority, so a consensus message is never stuck behind a large tx set.

There are many, many small optimizations and design decisions inside the overlay re-write, most of which was done by Marta. I'd recommend reading some of her docs for details:

- [`docs/RUST_OVERLAY_DESIGN.md`](./docs/RUST_OVERLAY_DESIGN.md): the overall architecture and rationale. Start here.
- [`docs/rust-overlay/`](./docs/rust-overlay): one document per subsystem.
  - [Transport](./docs/rust-overlay/transport.md)
  - [Peer connections and discovery](./docs/rust-overlay/peer-connections.md)
  - [Core ↔ overlay IPC](./docs/rust-overlay/ipc.md)
  - [SCP flooding](./docs/rust-overlay/scp-flooding.md)
  - [TX propagation](./docs/rust-overlay/tx-propagation.md)
  - [Mempool](./docs/rust-overlay/mempool.md)
  - [TX set fetching](./docs/rust-overlay/txset-fetching.md)

### Smaller optimizations

- **Account cache reads under a shared lock** ([#5505](https://github.com/stellar/stellar-core/pull/5505)). Validation looks up many accounts at once from many threads. A cache hit used to take an exclusive lock, so the threads queued behind each other; hits now share the lock.
- **A leader only validates what it can use** ([#5459](https://github.com/stellar/stellar-core/pull/5459)). The tx set build used to validate every candidate in the queue. It now validates only as many as the set can hold, plus a margin, and looks deeper only if it comes up short.
- **Fewer copies between core and the overlay** ([#5459](https://github.com/stellar/stellar-core/pull/5459)). Tx sets and queue contents cross the process boundary without being copied or re-encoded, and candidates are decoded in place from the bytes the overlay sent.
- **Hashing externalized transactions without rebuilding them** ([#5458](https://github.com/stellar/stellar-core/pull/5458)). After a ledger externalizes, core needs the hash of every transaction in it. It now hashes the bytes directly, not a rebuilt in-memory transaction.
- **Sending a whole tx set payload** ([#5497](https://github.com/stellar/stellar-core/pull/5497)). A new network connection normally starts by sending a little data and ramping up as the other side acknowledges it, so a large tx set takes several round trips to get out. We start connections with a large enough sending window that a pushed tx set goes out in full immediately (among other QUIC config adjustments).

## Results

**Setup:**

- **Network:** 90 validators (30 tier 1 orgs) across four AWS regions: `us-east-1` (N. Virginia), `us-west-2` (Oregon), `eu-central-1` (Frankfurt) and `ap-southeast-1` (Singapore). Some orgs have all three validators in one region, some have split validators. Distribution among regions is equal.
- **Machines:** `c6id.8xlarge`, which has 32 vCPUs and local NVMe storage.
- **Load:** 10,000 SAC payments per second, sustained for 10 minutes. All of the transfers are independent and non-conflicting, so they can be spread freely across clusters.
- **Parallelism:** the network is configured for 16 clusters, so up to 16 groups of transactions execute in parallel.
- **Settings:** a block time target of 800 ms. Tx sets travel as erasure-coded pieces, and the top level of the bucket list is written as 8 shards per group.
- **Pass rule:** on every node, the p75 block time is within 20% of the target (640 to 960 ms) and the p99 is at most twice the target (1,600 ms). Note this is a relatively
lax pass rule that is used here for consistency with previous tests, but should be tightened now that we are hitting our performance goals.

Note that there is a significant performance difference between the `c5` series (our recommended validator SKU today) and `c6` series, with very little price difference. I
believe the difference comes from better SIMD and signature verification capabilities on the newer `c6` processors. To give a sense of scale, the delta was almost 15% of total
block time.

**Result: pass on 90 of 90 validators.**

| | |
|---|---|
| Median block time | 810 ms |
| Block time p75 / p99 (median over nodes) | 876 ms / 1,060 ms |
| Payments included and applied | All. No failures and no drops |
| Payments per ledger | 8,338 |
| Other checks | All nodes in sync, no fork, no restarts |

Rough breakdown of timings within a ledger. Unless noted, these are means per ledger, pooled over all 90 nodes, taken between 150 s and 315 s into the load.

**Consensus**

| | Time | Notes |
|---|---|---|
| Trigger to first vote | 192 ms | Waiting for the leader's proposal and tx set |
| Receiving the tx set | 97 ms | From first hearing of a set to holding it |
| First vote to externalize | 295 ms | The consensus messages themselves |
| Externalize to ledger closed | 236 ms | The rest of execution, then the commit. From logs, over the whole load |

**Execution** (runs alongside consensus)

| | Time | Notes |
|---|---|---|
| Execution in all | 399 ms | Longer than first vote to externalize, so execution is what consensus waits on, not the other way round |
| of which tx set validation (`checkValid`) | 114 ms | |
| of which applying the transactions | 220 ms | 16 clusters in parallel, about 0.1 ms per payment |
| of which everything else | about 65 ms | Derived: the remainder of the 399 ms |
| Early executions that matched what externalized | 100% | No speculative execution was wasted, and no null ledgers |

**Commit**

| | Time | Notes |
|---|---|---|
| Commit in all | 113 ms | |
| of which the top-level bucket update | 18 ms | Sharded, 8 shards per group |
| of which everything else | about 95 ms | Derived: the remainder of the 113 ms |
| Single sorted bucket file, in the background | 12 ms | Not on the critical path |

**The leader's tx set**

| | Time | Notes |
|---|---|---|
| Finalizing the next tx set, during the commit | 172 ms | Longer than the commit it overlaps with (113 ms) |
| of which the top-up with late arrivals | 114 ms | |
| of which the structure check | 38 ms | |
| of which writing the XDR | 15 ms | |
| of which the validity pass | 12 ms | No selected transaction was removed |
| Leader's remaining work after the close | 40 ms | |

**Machine**

| | | Notes |
|---|---|---|
| Average busy CPUs | 7.1 of 32 | Averaged over the load |
| Core's main thread | 0.34 of one core | Averaged over the load |

Two things stand out. Execution (399 ms) takes longer than the consensus messages (295 ms), so the next improvement to block time has to come from execution, not consensus. And the finalization step (172 ms) no longer fits inside the commit (113 ms), mostly because of the top-up, which delays the leader's own close of the ledger.

### Performance with each update

Every run in the series that passed its checks, on the largest network each PR was tested on. Runs that failed any check are left out.

| PR | Tier 1 orgs | Load (TPS) | Median block time |
|---|---|---|---|
| [#5495](https://github.com/stellar/stellar-core/pull/5495), deterministic leader schedule\* | 10 | 3,000 | Not recorded (p75 about 2,110 ms, against a 2 s target) |
| [#5501](https://github.com/stellar/stellar-core/pull/5501), transactions sent to leaders\* | 16 | 5,000 | Not recorded (p75 1,030 ms, against a 1 s target) |
| [#5505](https://github.com/stellar/stellar-core/pull/5505), early tx set selection | 30 | 8,000 | 838 ms |
| [#5506](https://github.com/stellar/stellar-core/pull/5506), erasure-coded tx set push | 30 | 8,000 | 800 ms |
| [#5506](https://github.com/stellar/stellar-core/pull/5506), with simulated execution\* | 30 | 10,000 | 800 ms |
| [#5511](https://github.com/stellar/stellar-core/pull/5511) (same as final results above) | 30 | 10,000 | 810 ms |

\* Simulated execution: applying a ledger is replaced by a fixed delay. The runs without an asterisk executed every payment for real. The last four rows all had an 800 ms target.

### Configuration Reference

Here is a set of config flags that have been added as part of these experiments, and the values we set for performance tests.

Unconditional on this branch: scheduled leader rounds and 5-ledger terms, leader-only block building, the Rust QUIC overlay, leader tx-set push, and the execute/commit split.

| Gate / Setting | Used in this run | Controls |
|---|---|---|
| `EXPERIMENTAL_SPECULATIVE_LEDGER_APPLY` | `true` | Execute next ledger during consensus; commit at externalize |
| `EXPERIMENTAL_EARLY_TX_SET_SELECTION` | `true` | Select next leader's tx set during consensus on the current ledger |
| `EXPERIMENTAL_COMPLETE_TX_SET_DURING_COMMIT` | `true` (default `false`) | Finalize the early tx set on `ExecutedLedgerState` while committing the previous ledger |
| `TX_FLOOD_TARGET_LEADERS` | `2` | Upcoming round leaders receiving direct tx bodies (`0` = all validators in schedule) |
| `TX_FLOOD_LEGACY_ADVERTS` | `false` | Revert to legacy INV/GETDATA tx flooding |
| `EXPERIMENTAL_TX_SET_TREE` | `"coded"` (default `"off"`) | Tx-set push mode: `off`, `star`, `hash`, `rtt`, or `coded` (Reed-Solomon) |
| `EXPERIMENTAL_TX_SET_TREE_FANOUT` | `0` | Fanout of the `hash` and `rtt` push modes (`0` = minimum 2-hop fanout); not used by `coded` |
| `EXPERIMENTAL_SHARDED_TOP_BUCKET` | `8` (default `0`) | Shards per key group for `LtHash16` level-0 bucket (`0` = off; rejected on pubnet) |
| `BATCH_EXECUTOR_TASKS` | `0` | Worker tasks for parallel validation/decode (`0` = physical cores - 1) |
| `DISABLE_TX_META_FOR_TESTING` | `true` (default `false`) | Transaction meta is not produced |
| `METADATA_DEBUG_LEDGERS` | `0` | No debug meta is kept |
| `INVARIANT_CHECKS` | `[]` | No invariant checks run |
| `BUCKETLIST_DB_MEMORY_FOR_CACHING` | `4096` | Memory, in MB, for the bucket list's entry cache |
| `BUCKETLIST_DB_INDEX_PAGE_SIZE_EXPONENT` | `8` | Page size of the bucket index, as a power of two |


## Relevant PRs and Docs

| Change | PRs |
|---|---|
| Rust QUIC overlay and in-overlay mempool | [#5147](https://github.com/stellar/stellar-core/pull/5147), [#5450](https://github.com/stellar/stellar-core/pull/5450), `overlay-v2-shared` |
| Parallel tx-set validation (from `master`, merged into this branch) | [#5449](https://github.com/stellar/stellar-core/pull/5449), [#5453](https://github.com/stellar/stellar-core/pull/5453) |
| Millisecond close times, needed for sub-second blocks | [#5454](https://github.com/stellar/stellar-core/pull/5454) |
| Batched transaction responses in the overlay | [#5457](https://github.com/stellar/stellar-core/pull/5457) |
| Constant-time loadgen account selection; hashing externalized transactions without rebuilding them | [#5458](https://github.com/stellar/stellar-core/pull/5458) |
| Leader-only tx-set construction and zstd compression | [#5459](https://github.com/stellar/stellar-core/pull/5459) |
| Deterministic leader schedule (nomination removed) | [#5495](https://github.com/stellar/stellar-core/pull/5495) |
| Merge of #5457, #5458, #5459 and #5495 into `overlay-v2-shared` | [#5496](https://github.com/stellar/stellar-core/pull/5496) |
| Leader tx-set push | [#5497](https://github.com/stellar/stellar-core/pull/5497) |
| Apply-time tx-set validation and speculative execution | [#5498](https://github.com/stellar/stellar-core/pull/5498) |
| Earlier README results (48 validators, 5,000 TPS; superseded by this document) | [#5499](https://github.com/stellar/stellar-core/pull/5499) |
| Leader-targeted tx dissemination and admission check | [#5501](https://github.com/stellar/stellar-core/pull/5501) |
| Leader terms and proposal pre-validation | [#5502](https://github.com/stellar/stellar-core/pull/5502) |
| First attempt at early tx-set selection (closed; its commits are in #5505) | [#5503](https://github.com/stellar/stellar-core/pull/5503) |
| Earlier README results (real apply at 90 validators; superseded by this document) | [#5504](https://github.com/stellar/stellar-core/pull/5504) |
| Early tx-set selection, and the leader's head start on execution | [#5505](https://github.com/stellar/stellar-core/pull/5505) |
| Erasure-coded tx-set delivery through relays | [#5506](https://github.com/stellar/stellar-core/pull/5506) |
| Sharded level-0 bucket list (`LtHash16`) | [#5510](https://github.com/stellar/stellar-core/pull/5510) |
| Tx-set finalization during commit, and apply-path optimizations | [#5511](https://github.com/stellar/stellar-core/pull/5511) |

Overlay internals are documented in [`docs/RUST_OVERLAY_DESIGN.md`](./docs/RUST_OVERLAY_DESIGN.md) and [`docs/rust-overlay/`](./docs/rust-overlay). Build instructions are unchanged from `master`; see [`INSTALL.md`](./INSTALL.md).


