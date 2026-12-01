// F11.2 ContactDB cap grinder for Session Router.
//
// Floods a subject relay's blinded-key client-contact (CC) store with many
// distinct, validly-signed CCs to prove that ContactDB enforces its
// max-stored-client-contacts cap (F11.2): the store must climb to exactly the
// configured cap and plateau, refusing (not evicting) further new keys.
//
// Unlike sr_loadgen -- which stands up a swarm of reachable clients, each
// publishing its single own CC -- this uses ONE embeddable client that builds
// paths into the testnet and then mints MANY distinct root/blinded keypairs and
// publishes a fresh, valid encrypted CC for each over its paths.  A client
// cannot send a direct relay-to-relay publish_cc (F11.1: that command is
// registered only on RELAY_ALPN connections, link_manager.cpp), so every publish
// goes the client route: SessionEndpoint::publish_client_contact() sends the
// encrypted CC down paths with a 0..3 location, and the receiving relay forwards
// it to the DHT-closest relays (handle_path_publish_cc -> handle_publish_cc,
// source_is_relay=false).  With a small relay set each CC lands on the subject by
// key proximity, so no keyspace grind is needed.
//
// CCs are minted with the real library primitives (no hand-rolled crypto):
//   root    = Ed25519SecretKey::generate()
//   blinded = Ed25519BlindedKey{root, crypto::blinding::CLIENT_CONTACT}
//   enc     = ClientContact{root.to_pubkey(), {}, protos, now}.encrypt_and_sign(blinded)
// The inner introset is opaque to put_cc (it only parses i/n/t/x/~), so a minimal
// CC with no intros is accepted and stored.  Each round re-signs every key with a
// fresh signed_at and republishes, which refreshes the TTL of the stored entries
// and keeps re-firing the capacity refusal on the overflow, holding the subject
// at its cap for as long as the grinder runs (TTL purge is ~20min).
//
// All configuration is via environment variables:
//   SR_CCGRIND_N          distinct keys to mint & publish   (default 4000)
//   SR_CCGRIND_SUBJECT    subject relay .snode (strict-edge)(default "" = natural spread)
//   SR_CCGRIND_BOOTSTRAP  path to bootstrap.signed          (default /root/xeqm-val/bootstrap.signed)
//   SR_CCGRIND_DIR        client data dir                   (default /root/xeqm-val/ccgrind)
//   SR_CCGRIND_HOPS       client-hops                       (default 1, or 2 if subject set)
//   SR_CCGRIND_RATE_US    delay between publishes (us)       (default 1000)
//   SR_CCGRIND_HOLD_MS    pause between refresh rounds (ms)  (default 60000)
//   SR_CCGRIND_ROUNDS     number of rounds, 0 = until signal (default 0)
//
// Prints per-round progress to stderr; an external sampler reads the subject
// relay's num_client_contacts over its rpc.sock and RSS from /proc.

#include "config/config.hpp"
#include "config/definition.hpp"
#include "contact/client_contact.hpp"
#include "crypto/crypto.hpp"
#include "crypto/keys.hpp"
#include "handlers/session.hpp"
#include "net/policy.hpp"
#include "router/router.hpp"
#include "util/time.hpp"

#include <session/router_context.hpp>

#include <oxen/quic/loop.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

extern "C"
{
#include <pthread.h>
}

using namespace std::literals;

static std::string env_s(const char* k, std::string def)
{
    const char* v = std::getenv(k);
    return v ? std::string{v} : def;
}
static int env_i(const char* k, int def)
{
    const char* v = std::getenv(k);
    return v ? std::atoi(v) : def;
}

int main()
{
    const int N = env_i("SR_CCGRIND_N", 4000);
    const std::string subject = env_s("SR_CCGRIND_SUBJECT", "");
    const std::string bootstrap = env_s("SR_CCGRIND_BOOTSTRAP", "/root/xeqm-val/bootstrap.signed");
    const std::string base = env_s("SR_CCGRIND_DIR", "/root/xeqm-val/ccgrind");
    const int hops = env_i("SR_CCGRIND_HOPS", subject.empty() ? 1 : 2);
    const int rate_us = env_i("SR_CCGRIND_RATE_US", 1000);
    const int hold_ms = env_i("SR_CCGRIND_HOLD_MS", 60000);
    const int rounds = env_i("SR_CCGRIND_ROUNDS", 0);

    // Own the termination signals so we can shut the client down cleanly.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &mask, nullptr);

    std::filesystem::create_directories(base);

    std::string ini;
    ini += "[router]\nnetid=xeqm\ndata-dir=" + base + "\n";
    // reachable=true so the client builds inbound paths (and thus has active paths to publish over).
    ini += "[network]\nreachable=true\n";
    ini += "[paths]\nclient-hops=" + std::to_string(hops)
         + "\ninbound-hops=1\ninbound-paths=4\noutbound-paths=4\n";
    if (!subject.empty())
        ini += "strict-edge=" + subject + "\n";
    ini += "[bootstrap]\nadd-node=" + bootstrap + "\n";
    ini += "[logging]\ntype=file\nfile=" + base + "/ccgrind.log\nlevel=warn\n";

    std::cerr << "sr_ccgrind: N=" << N << " hops=" << hops
              << (subject.empty() ? "" : (" strict-edge=" + subject)) << " rate_us=" << rate_us
              << " hold_ms=" << hold_ms << " rounds=" << rounds << "\n";

    // Pre-generate N distinct root + blinded keypairs.  These are reused every round (re-signed with
    // a fresh signed_at), so the pool of distinct blinded keys is fixed and exactly N.
    struct Key
    {
        srouter::Ed25519SecretKey root;
        srouter::Ed25519BlindedKey blinded;
    };
    std::vector<Key> keys;
    keys.reserve(N);
    for (int i = 0; i < N; i++)
    {
        auto root = srouter::Ed25519SecretKey::generate();
        srouter::Ed25519BlindedKey blinded{root, srouter::crypto::blinding::CLIENT_CONTACT};
        keys.push_back(Key{std::move(root), std::move(blinded)});
    }
    std::cerr << "sr_ccgrind: minted " << keys.size() << " distinct blinded keys\n";

    srouter::Config conf{srouter::config::Type::EmbeddedClient, ini};
    auto ctx = std::make_unique<srouter::Context>(/*embedded=*/true, std::move(conf));
    auto* router = ctx->router;

    std::promise<void> connected;
    std::atomic<bool> is_connected{false};
    router->on_connected(
        [&] {
            if (!is_connected.exchange(true))
                connected.set_value();
        },
        /*with_path=*/true,
        /*persist=*/false);

    std::cerr << "sr_ccgrind: waiting for path-up (<=120s)...\n";
    if (connected.get_future().wait_for(120s) != std::future_status::ready)
    {
        std::cerr << "sr_ccgrind: ERROR: no active path within 120s; aborting\n";
        return 1;
    }
    std::cerr << "sr_ccgrind: connected; endpoint has active paths\n";

    auto& ep = router->session_endpoint();
    auto& loop = router->loop();

    std::atomic<bool> stop{false};
    std::thread sig_thread{[&] {
        int signo = 0;
        sigwait(&mask, &signo);
        std::cerr << "sr_ccgrind: signal " << signo << " received; stopping\n";
        stop = true;
    }};

    int round = 0;
    while (!stop)
    {
        round++;
        size_t published = 0;
        for (auto& k : keys)
        {
            if (stop)
                break;
            // encrypt_and_sign stamps a fresh signed_at (time_now_ms) into the wrapper, so each
            // round refreshes the stored entries' TTL and re-pressures the cap on the overflow.
            srouter::ClientContact cc{
                k.root.to_pubkey(), {}, srouter::protocol_flag::INIT_V2, srouter::time_now_ms()};
            std::string enc = cc.encrypt_and_sign(k.blinded);
            loop.call([&ep, enc = std::move(enc)]() { ep.publish_client_contact(enc); });
            published++;
            if (rate_us > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(rate_us));
        }
        std::cerr << "sr_ccgrind: round " << round << " published=" << published << " distinct CCs\n";

        if (rounds > 0 && round >= rounds)
            break;

        for (int slept = 0; slept < hold_ms && !stop; slept += 200)
            std::this_thread::sleep_for(200ms);
    }

    std::cerr << "sr_ccgrind: shutting down after " << round << " round(s)\n";

    // Unblock the signal thread if we are exiting on the rounds limit rather than a signal.
    if (!stop)
        pthread_kill(sig_thread.native_handle(), SIGTERM);
    sig_thread.join();

    ctx.reset();  // clean blocking shutdown of the client
    std::cerr << "sr_ccgrind: done\n";
    return 0;
}
