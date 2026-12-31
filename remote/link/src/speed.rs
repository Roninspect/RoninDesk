//! How fast to send. Loss alone does not mean that the line is full: Wi-Fi and
//! mobile lose packets all the time. A full line also makes packets late, or
//! loses very many. Only then does this pass the loss on to BBR, which
//! otherwise finds the speed from what arrives.

use std::{any::Any, sync::Arc, time::Duration};

use noq_proto::{
    congestion::{Bbr3Config, Controller, ControllerFactory, ControllerMetrics},
    RttEstimator,
};
use std::time::Instant;

/// Losing more than this share of what was sent is never just bad luck.
const TOO_MUCH: f64 = 0.15;
const COUNT_OVER: u64 = 200;

#[derive(Debug)]
pub struct Calm {
    bbr: Box<dyn Controller>,
    late: bool,
    sent: u64,
    lost: u64,
    much: bool,
}

#[derive(Debug, Default)]
pub struct CalmConfig(Arc<Bbr3Config>);

impl ControllerFactory for CalmConfig {
    fn build(self: Arc<Self>, now: Instant, mtu: u16) -> Box<dyn Controller> {
        Box::new(Calm { bbr: self.0.clone().build(now, mtu), late: false, sent: 0, lost: 0, much: false })
    }
}

/// Packets take clearly longer than they can, so they wait in a queue somewhere.
fn queueing(now: Duration, best: Duration) -> bool {
    now > best + best / 4 + Duration::from_millis(20)
}

impl Calm {
    fn full(&self) -> bool {
        self.late || self.much
    }
}

impl Controller for Calm {
    fn on_sent(&mut self, now: Instant, bytes: u64, largest: u64) {
        self.bbr.on_sent(now, bytes, largest);
    }

    fn on_packet_sent(&mut self, now: Instant, bytes: u16, pn: u64) {
        self.sent += 1;
        if self.sent >= COUNT_OVER {
            self.much = self.lost as f64 > self.sent as f64 * TOO_MUCH;
            self.sent = 0;
            self.lost = 0;
        }
        self.bbr.on_packet_sent(now, bytes, pn);
    }

    fn on_cwnd_limited(&mut self) {
        self.bbr.on_cwnd_limited();
    }

    fn on_ack(&mut self, now: Instant, sent: Instant, bytes: u64, pn: u64, app_limited: bool, rtt: &RttEstimator) {
        self.late = queueing(rtt.get(), rtt.min());
        self.bbr.on_ack(now, sent, bytes, pn, app_limited, rtt);
    }

    fn on_end_acks(&mut self, now: Instant, in_flight: u64, app_limited: bool, largest: Option<u64>) {
        self.bbr.on_end_acks(now, in_flight, app_limited, largest);
    }

    fn on_congestion_event(&mut self, now: Instant, sent: Instant, nothing_arrives: bool, ecn: bool, bytes: u64, largest: u64) {
        if self.full() || nothing_arrives || ecn {
            self.bbr.on_congestion_event(now, sent, nothing_arrives, ecn, bytes, largest);
        }
    }

    fn on_packet_lost(&mut self, bytes: u16, pn: u64, now: Instant) {
        self.lost += 1;
        if self.full() {
            self.bbr.on_packet_lost(bytes, pn, now);
        }
    }

    fn on_spurious_congestion_event(&mut self) {
        self.bbr.on_spurious_congestion_event();
    }

    fn on_mtu_update(&mut self, mtu: u16) {
        self.bbr.on_mtu_update(mtu);
    }

    fn on_ack_frequency_update(&mut self, threshold: u64, delay: Duration) {
        self.bbr.on_ack_frequency_update(threshold, delay);
    }

    fn window(&self) -> u64 {
        self.bbr.window()
    }

    fn metrics(&self) -> ControllerMetrics {
        self.bbr.metrics()
    }

    fn clone_box(&self) -> Box<dyn Controller> {
        Box::new(Calm { bbr: self.bbr.clone_box(), ..*self })
    }

    fn initial_window(&self) -> u64 {
        self.bbr.initial_window()
    }

    fn into_any(self: Box<Self>) -> Box<dyn Any> {
        self
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn uneven_delay_is_not_a_queue_but_a_long_wait_is() {
        let ms = Duration::from_millis;
        assert!(!queueing(ms(3), ms(1)));
        assert!(!queueing(ms(110), ms(90)));
        assert!(!queueing(ms(255), ms(240)));
        assert!(queueing(ms(60), ms(10)));
        assert!(queueing(ms(400), ms(240)));
    }

    #[test]
    fn heavy_loss_counts_even_without_delay() {
        let start = Instant::now();
        let mut c = Calm { bbr: Arc::new(Bbr3Config::default()).build(start, 1200), late: false, sent: 0, lost: 0, much: false };
        for pn in 0..COUNT_OVER * 2 {
            c.on_packet_sent(start, 1200, pn);
            if pn % 20 == 0 {
                c.on_packet_lost(1200, pn, start);
            }
        }
        assert!(!c.full(), "5% is bad luck");
        for pn in COUNT_OVER * 2..COUNT_OVER * 4 {
            c.on_packet_sent(start, 1200, pn);
            if pn % 4 == 0 {
                c.on_packet_lost(1200, pn, start);
            }
        }
        assert!(c.full(), "25% is not");
    }
}
