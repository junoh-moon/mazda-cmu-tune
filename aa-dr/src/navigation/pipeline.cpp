#include "pipeline.h"
#include <cmath>
#include <cstring>
#include <limits>

namespace mx5 { namespace navigation {
namespace {
const double PI=3.14159265358979323846;
uint64_t max64(uint64_t a,uint64_t b) { return a>b?a:b; }
uint64_t min64(uint64_t a,uint64_t b) { return a<b?a:b; }
uint64_t add(uint64_t a,uint64_t b) {
    return UINT64_MAX-a<b?UINT64_MAX:a+b;
}
bool finite(double x) { return std::isfinite(x); }
// Local-plane distance (m) and its course (rad, [0,2pi)) from q to p.
double fix_distance(const adapter::PositionInput& p,const adapter::PositionInput& q,double* course) {
    double dlon=p.longitude_deg-q.longitude_deg;
    if (dlon>180) dlon-=360;
    if (dlon< -180) dlon+=360;
    const double north=(p.latitude_deg-q.latitude_deg)*111320;
    const double east=dlon*111320*std::cos((p.latitude_deg+q.latitude_deg)*0.5*PI/180);
    double c=std::atan2(east,north); if (c<0) c+=2*PI;
    *course=c;
    return std::sqrt(north*north+east*east);
}
}
ModelProfile research_model_profile() {
    ModelProfile p={2047.0,-0.000658615,0.01,-100.0,0,1,
                    100000000ULL,10.0,0.15};
    return p;
}
Pipeline::Pipeline() : size_(0), watermark_(0), raw_epoch_(0),
    last_yaw_time_(0), interval_seq_(0), position_seq_(0), wheel_conflict_since_(0),
    rail_wheel_time_(0), rail_wheel_moving_(false),
    qualified_anchor_call_sequence_(0), last_qualified_position_call_sequence_(0),
    qualified_observed_position_call_sequence_(0), qualified_stale_position_cutoff_ns_(0),
    qualified_stale_position_call_sequence_(0),
    qualified_anchor_paired_(false), position_mode_(-1),
    configured_(false), model_(false), have_fix_(false),
    qualified_retired_(false), retired_from_generation_(0),
    qualified_revoker_(0), qualified_revoker_user_(0), qualified_owner_(0),
    reverse_latch_(false), latch_valid_(false), latch_value_(0), latch_time_(0),
    latch_received_(0), latch_epoch_(0), latch_seq_(0),
    assumed_forward_(false), assumed_time_(0), assumed_epoch_(0), assumptions_(0),
    af_count_(0), af_last_ns_(0), af_blocked_(false), contradiction_seeded_(false),
    seed_from_assumption_(false), contradictions_(0), contradiction_ns_(0), contradiction_cause_("none"),
    beta_enabled_(false), beta_have_prev_(false), beta_gate_(BETA_GATE_DISABLED),
    beta_core_result_(MX5_DR_E_CONFIG), beta_core_failure_(MX5_DR_OK), beta_mode_(-1), beta_position_seq_(0),
    beta_conflict_since_(0), beta_rotation_rad_(0), beta_rotation_budget_m_(0),
    beta_have_heading_ref_(false), beta_resync_count_(0), beta_resync_innovation_(0), beta_resync_ns_(0),
    beta_fix_ns_(0), beta_fix_agrees_(false), beta_pending_entry_(BETA_GATE_WAITING),
    beta_streak_(false), beta_streak_mono_(0), beta_streak_utc_(0),
    reverse_exit_seen_(false), beta_reverse_suspect_(false), reverse_any_seen_(false),
    keep_latch_on_reset_(false), last_latch_clear_(LATCH_CLEAR_RESET), beta_reverse_fast_since_(0),
    beta_record_seq_(0), beta_yaw_size_(0), beta_yaw_next_(0), tunnel_map_(0),
    tunnel_fix_ns_(0), tunnel_fix_utc_(0), low_gyro_on_(true), position_shift_on_(false),
    shift_anchor_id_(0), shift_raw_lat_(0), shift_raw_lon_(0), shift_along_m_(0), shift_note_next_(0) {
    std::memset(shift_notes_,0,sizeof shift_notes_);
    std::memset(beta_records_,0,sizeof beta_records_);
    std::memset(&tunnel_,0,sizeof tunnel_); std::memset(&sensor_core_,0,sizeof sensor_core_);
    std::memset(&g3_,0,sizeof g3_); g3_.first_move_reverse=-1;
    std::memset(&shadow_core_,0,sizeof shadow_core_); std::memset(&wheel_ep_,0,sizeof wheel_ep_);
    std::memset(latch_clears_,0,sizeof latch_clears_);
    std::memset(af_run_,0,sizeof af_run_); std::memset(&assumption_,0,sizeof assumption_);
    std::memset(&core_,0,sizeof core_); std::memset(&status_,0,sizeof status_);
    std::memset(&yaw_rail_,0,sizeof yaw_rail_);
    std::memset(&beta_core_,0,sizeof beta_core_);
    beta_=runtime::beta_profile_tunnel(); beta_prev_=adapter::Observation();
    fault_calibration_=FaultCalibration();
    std::memset(raw_seq_,0,sizeof raw_seq_); std::memset(raw_time_,0,sizeof raw_time_);
    for (unsigned i=0;i<4;++i) raw_transport_[i]=-1;
    clear_history();
    band_size_=band_next_=0;
    profile_=research_model_profile();
}
Pipeline::~Pipeline() {
    // A worker may be replaced while its last bounded publication remains
    // selectable. Retire that candidate before releasing the owner.
    if(configured_&&!model_&&owns_qualified_revoker()&&!qualified_retired_)
        qualified_revoker_(qualified_revoker_user_);
}
bool Pipeline::init_model(const ModelProfile& p,const mx5_dr_config& c,mx5_dr_context x,bool auto_bias,bool gps_wheel,
                          bool reverse_latch) {
    const bool valid_profile=finite(p.yaw_zero)&&finite(p.yaw_rad_per_count)&&p.yaw_rad_per_count!=0 &&
        finite(p.wheel_kmh_per_count)&&p.wheel_kmh_per_count>0 &&
        finite(p.wheel_zero_kmh)&&p.reorder_ns<=c.sample_age_max_ns &&
        finite(p.anchor_error_m)&&p.anchor_error_m>=0 &&
        finite(p.heading_error_rad)&&p.heading_error_rad>=0;
    if(configured_&&!model_&&owns_qualified_revoker()) {
        const uint64_t previous=context().generation;
        const uint64_t next=qualified_revoker_(qualified_revoker_user_);
        if(!next||next>UINT32_MAX||next<=previous) {
            mx5_dr_context terminal=context();terminal.generation=UINT64_MAX;
            reset_state(terminal);configured_=false;
            status_.result=PIPELINE_BAD_INPUT;
            qualified_revoker_=0;qualified_revoker_user_=0;qualified_owner_=0;
            return false;
        }
        x.generation=next;
        if(!valid_profile) {
            reset_state(x);configured_=false;
            status_.result=PIPELINE_BAD_INPUT;
            qualified_revoker_=0;qualified_revoker_user_=0;qualified_owner_=0;
            return false;
        }
    }
    if(!valid_profile)return false;
    model_=true; profile_=p; qualified_retired_=false;retired_from_generation_=0;
    reverse_latch_=reverse_latch; clear_latch(); reverse_exit_seen_=reverse_any_seen_=false;
    af_blocked_=false; seed_from_assumption_=false;
    beta_enabled_=false; beta_gate_=BETA_GATE_DISABLED;
    qualified_stale_position_cutoff_ns_=0;
    qualified_stale_position_call_sequence_=0;
    qualified_revoker_=0; qualified_revoker_user_=0;
    qualified_owner_=0;
    gyro_bias_.configure(auto_bias,p.yaw_zero,c.sample_age_max_ns);
    gps_wheel_.configure(gps_wheel,c.sample_age_max_ns);
    configured_=mx5_dr_init_model(&core_,&c,x)==MX5_DR_OK;
    if (configured_) reset_state(x);
    else status_.result=PIPELINE_BAD_INPUT;
    return configured_;
}
bool Pipeline::init_qualified(const mx5_dr_config& c,mx5_dr_context x) {
    const bool same_source_session=configured_&&!model_&&
        x.source_epoch==context().source_epoch&&x.session_epoch==context().session_epoch;
    // This entry replaces the revoker before reset_state can see its owner.
    if(same_source_session)preserve_discarded_positions();
    if(configured_&&!model_&&owns_qualified_revoker()) {
        const uint64_t previous=context().generation;
        const uint64_t next=qualified_revoker_(qualified_revoker_user_);
        if(!next||next>UINT32_MAX||next<=previous) {
            mx5_dr_context terminal=context();terminal.generation=UINT64_MAX;
            reset_state(terminal);configured_=false;
            status_.result=PIPELINE_BAD_INPUT;
            qualified_revoker_=0;qualified_revoker_user_=0;qualified_owner_=0;
            return false;
        }
        x.generation=next;
    }
    model_=false; qualified_retired_=false;retired_from_generation_=0;
    qualified_revoker_=0; qualified_revoker_user_=0;qualified_owner_=0;
    reverse_latch_=false; clear_latch(); beta_enabled_=false; beta_gate_=BETA_GATE_DISABLED;
    // MODEL assumptions cannot remain attached to a new qualified domain.
    status_.uncertainties=0;
    gyro_bias_.configure(false,profile_.yaw_zero,c.sample_age_max_ns);
    gps_wheel_.configure(false,c.sample_age_max_ns);
    configured_=mx5_dr_init(&core_,&c,x)==MX5_DR_OK;
    if (configured_) reset_state(x);
    else status_.result=PIPELINE_BAD_INPUT;
    if(!same_source_session) {
        qualified_observed_position_call_sequence_=0;
        qualified_stale_position_cutoff_ns_=0;
        qualified_stale_position_call_sequence_=0;
    }
    return configured_;
}
bool Pipeline::bind_qualified_revoker(QualifiedRevoker revoke,void* user) {
    if(!configured_||model_||qualified_revoker_||!revoke||
       !context().generation||context().generation>UINT32_MAX)return false;
    qualified_revoker_=revoke;qualified_revoker_user_=user;qualified_owner_=this;return true;
}
bool Pipeline::retire_qualified() {
    if(!configured_||model_||!owns_qualified_revoker())return false;
    if(qualified_retired_)return true;
    const uint64_t previous=context().generation;
    const uint64_t next=qualified_revoker_(qualified_revoker_user_);
    if(!next||next>UINT32_MAX||next<=previous) {
        mx5_dr_context terminal=context();terminal.generation=UINT64_MAX;
        reset_state(terminal);configured_=false;status_.result=PIPELINE_BAD_INPUT;
        return false;
    }
    mx5_dr_context x=context();x.generation=next;
    reset_state(x);qualified_retired_=true;retired_from_generation_=previous;
    return true;
}
bool Pipeline::rearm_qualified(const mx5_dr_config& c,mx5_dr_context x) {
    if(!configured_||model_||!owns_qualified_revoker()||!qualified_retired_||
       !x.source_epoch||!x.session_epoch||x.generation<=retired_from_generation_||
       x.generation>UINT32_MAX)return false;
    // The old lifetime was invalidated before this call. The incoming BEGIN
    // may precede a later captured GAP, so retain its original generation.
    const bool same_source_session=x.source_epoch==context().source_epoch&&
        x.session_epoch==context().session_epoch;
    if(mx5_dr_init(&core_,&c,x)!=MX5_DR_OK) {
        configured_=false;status_.result=PIPELINE_BAD_INPUT;return false;
    }
    reset_state(x);qualified_retired_=false;retired_from_generation_=0;
    if(!same_source_session) {
        qualified_observed_position_call_sequence_=0;
        qualified_stale_position_cutoff_ns_=0;
        qualified_stale_position_call_sequence_=0;
    }
    return true;
}
void Pipeline::preserve_discarded_positions() {
    if(!configured_||model_||!owns_qualified_revoker())return;
    // Retirement can discard callbacks queued beyond the drain watermark.
    // Keep the same negative evidence as later old-generation delivery, but
    // never mark these unprocessed callbacks as applied or infer sample time.
    for(size_t j=0;j<size_;++j)if(queue_[j].kind==POSITION_EVENT) {
        const adapter::Observation& o=queue_[j].observation;
        qualified_stale_position_cutoff_ns_=max64(qualified_stale_position_cutoff_ns_,o.mono_ns);
        qualified_stale_position_call_sequence_=max64(qualified_stale_position_call_sequence_,
                                                      o.call_sequence);
    }
}
void Pipeline::reset_state(mx5_dr_context x) {
    if (!configured_) return;
    if(!model_&&owns_qualified_revoker()) {
        if(x.source_epoch==context().source_epoch&&x.session_epoch==context().session_epoch)
            preserve_discarded_positions();
        else {
            qualified_observed_position_call_sequence_=0;
            qualified_stale_position_cutoff_ns_=0;
            qualified_stale_position_call_sequence_=0;
        }
    }
    // BETA_DECISIONS 3.4: a reset ends the latch (it may discard a queued or
    // in-flight REVERSE change) and a source epoch change also forgets the
    // producer's history. Exception (task E): the runtime's small-gap input
    // rejection keeps the latch unless a queued REVERSE message is discarded.
    if(reverse_latch_) {
        bool queued_reverse=false;
        for(size_t j=0;j<size_;++j)if(queue_[j].kind==REVERSE_EVENT)queued_reverse=true;
        // G3 (observation only): a discarded queued change is lost even
        // when the latch was not valid.
        if(queued_reverse)++g3_.reverse_unsure;
        if(keep_latch_on_reset_) {
            if(queued_reverse)drop_latch(LATCH_CLEAR_RESET);
        } else {
            const bool epoch=x.source_epoch!=context().source_epoch;
            if(epoch)reverse_exit_seen_=reverse_any_seen_=false;
            drop_latch(epoch?LATCH_CLEAR_SOURCE_EPOCH:LATCH_CLEAR_RESET);
        }
    }
    if(ws_on_&&beta_enabled_) {
        // Wheel scale: a REVERSE change discarded with the queue still
        // reaches the scale (the queue is in time order); then the pairing
        // and wheel chain end. k and the applied factor stay.
        for(size_t j=0;j<size_;++j)
            if(queue_[j].kind==REVERSE_EVENT)ws_.reverse(queue_[j].time,int(queue_[j].value));
        ws_.break_chain();
    }
    mx5_dr_reset(&core_,x); gyro_bias_.reset(); gps_wheel_.reset(); size_=0; watermark_=0; raw_epoch_=0;
    // G3: queued/rejected yaw is lost; the boot-lifetime integral stays but
    // its continuity ends here.
    ++g3_.breaks;
    reset_beta(x);
    fault_calibration_.valid=false;
    std::memset(raw_seq_,0,sizeof raw_seq_); std::memset(raw_time_,0,sizeof raw_time_);
    for (unsigned i=0;i<4;++i) raw_transport_[i]=-1;
    last_yaw_time_=0; interval_seq_=0; position_seq_=0; position_mode_=-1;
    rail_wheel_time_=0; rail_wheel_moving_=false;
    qualified_anchor_call_sequence_=last_qualified_position_call_sequence_=0;
    qualified_anchor_paired_=false;
    wheel_conflict_since_=0;clear_history();
    band_size_=band_next_=0;
    have_fix_=false; status_.have_speed=status_.have_yaw=status_.have_reverse=false;
    status_.result=PIPELINE_WAITING; status_.core_result=MX5_DR_E_NO_SEED;
}
void Pipeline::reset(mx5_dr_context x) {
    if(!configured_)return;
    if(!model_&&owns_qualified_revoker()&&qualified_retired_) {
        x.generation=context().generation;reset_state(x);return;
    }
    if(!model_&&owns_qualified_revoker()) {
        const uint64_t previous=context().generation;
        const uint64_t next=qualified_revoker_(qualified_revoker_user_);
        if(!next||next>UINT32_MAX||next<=previous) {
            x.generation=UINT64_MAX;reset_state(x);configured_=false;
            status_.result=PIPELINE_BAD_INPUT;return;
        }
        x.generation=next;
        qualified_retired_=true;retired_from_generation_=previous;
    }
    reset_state(x);
}
bool Pipeline::restart_model_prediction(mx5_dr_context x) {
    if (!configured_ || !model_) return false;
    GyroBias applied=gyro_bias_; applied.restart_prediction();
    GpsWheel wheel_applied=gps_wheel_; wheel_applied.restart_prediction();
    const uint64_t epoch=raw_epoch_;
    uint64_t seq[4],time[4]; int transport[4];
    std::memcpy(seq,raw_seq_,sizeof seq); std::memcpy(time,raw_time_,sizeof time);
    std::memcpy(transport,raw_transport_,sizeof transport);
    reset(x);
    gyro_bias_=applied; gps_wheel_=wheel_applied; raw_epoch_=epoch;
    std::memcpy(raw_seq_,seq,sizeof seq); std::memcpy(raw_time_,time,sizeof time);
    std::memcpy(raw_transport_,transport,sizeof transport);
    return true;
}
PipelineResult Pipeline::fault(PipelineResult r) {
    FaultCalibration before=FaultCalibration();
    before.valid=configured_;
    if(before.valid) { before.gyro=gyro_bias_.status();before.wheel=gps_wheel_.status(); }
    mx5_dr_context x=context();
    bool exhausted=x.generation==UINT64_MAX;
    if(configured_&&!model_&&owns_qualified_revoker()&&!qualified_retired_) {
        const uint64_t next=qualified_revoker_(qualified_revoker_user_);
        if(!next||next>UINT32_MAX||next<=x.generation) exhausted=true;
        else { retired_from_generation_=x.generation;x.generation=next;qualified_retired_=true; }
    } else if (!exhausted && (model_||!owns_qualified_revoker())) ++x.generation;
    if(exhausted)x.generation=UINT64_MAX;
    if (configured_) reset_state(x);
    fault_calibration_=before;
    // Clearing estimate flags alone is insufficient: a later snapshot query
    // recomputes validity from the still-seeded core. Reset before disabling.
    if (exhausted) configured_=false;
    ++status_.resets; ++status_.rejected; status_.result=r;
    return r;
}
PipelineResult Pipeline::reject_core(PipelineResult r) {
    if(!model_&&owns_qualified_revoker()) {
        const mx5_dr_result cause=status_.core_result;
        fault(r);
        status_.core_result=cause;
    } else status_.result=r;
    return r;
}
PipelineResult Pipeline::insert(const Event& e) {
    if (!configured_ || !e.time || e.received<e.time) return fault(PIPELINE_BAD_INPUT);
    if (e.time<watermark_) return fault(PIPELINE_LATE);
    if (size_==CAPACITY) return fault(PIPELINE_OVERFLOW);
    size_t at=size_;
    while (at && (queue_[at-1].time>e.time ||
           (queue_[at-1].time==e.time && queue_[at-1].kind>e.kind))) {
        queue_[at]=queue_[at-1]; --at;
    }
    queue_[at]=e; ++size_; ++status_.events;
    status_.last_received_ns=max64(status_.last_received_ns,e.received);
    status_.result=PIPELINE_OK; return PIPELINE_OK;
}
PipelineResult Pipeline::enqueue_raw(const RawEvent& r) {
    // Any source epoch change ends the latch; so does a REVERSE message the
    // pipeline could not accept (its change would otherwise be lost).
    if(reverse_latch_&&latch_valid_&&r.epoch!=latch_epoch_) {
        drop_latch(LATCH_CLEAR_SOURCE_EPOCH);reverse_exit_seen_=reverse_any_seen_=false;
    }
    // Rule F: an assumption belongs to its source epoch like the real latch.
    if(reverse_latch_&&assumed_forward_&&r.epoch!=assumed_epoch_) { clear_latch(); assumption_lost(); }
    const PipelineResult result=enqueue_raw_event(r);
    if(r.kind==REVERSE&&result!=PIPELINE_OK)++g3_.reverse_unsure;   // G3 observation only
    if(reverse_latch_&&r.kind==REVERSE&&result!=PIPELINE_OK) {
        drop_latch(LATCH_CLEAR_REJECTED_REVERSE); assumption_lost();
    }
    return result;
}
PipelineResult Pipeline::enqueue_raw_event(const RawEvent& r) {
    if (!configured_||!model_||r.kind<WHEELS||r.kind>REVERSE||!r.epoch||
        !r.receive_seq||!r.received_ns) return fault(PIPELINE_BAD_INPUT);
    if (raw_epoch_ && raw_epoch_!=r.epoch) return fault(PIPELINE_SOURCE_RESET);
    raw_epoch_=r.epoch;
    if (r.receive_seq<=raw_seq_[r.kind]) return fault(PIPELINE_BAD_INPUT);
    uint64_t time=r.received_ns;
    if (r.source_mono_ms<0 ||
        uint64_t(r.source_mono_ms)>UINT64_MAX/1000000ULL) return fault(PIPELINE_CLOCK_RESET);
    if (r.source_mono_ms) {
        time=uint64_t(r.source_mono_ms)*1000000ULL;
        status_.uncertainties|=TRANSPORT_TIME_MODEL;
    } else status_.uncertainties|=RECEIPT_TIME_MODEL;
    if (!time||time>r.received_ns||time<raw_time_[r.kind]) return fault(PIPELINE_CLOCK_RESET);
    // A change between receipt and transport clocks invalidates the learned
    // calibration and anchor together; never switch model units inside an outage.
    if ((gyro_bias_.status().enabled || gps_wheel_.status().enabled) && raw_transport_[r.kind]!=-1 &&
        raw_transport_[r.kind]!=int(r.source_mono_ms!=0)) return fault(PIPELINE_CLOCK_RESET);
    raw_transport_[r.kind]=int(r.source_mono_ms!=0);
    raw_seq_[r.kind]=r.receive_seq; raw_time_[r.kind]=time;
    Event e=Event(); e.time=time; e.received=r.received_ns;
    e.evidence.source_id=uint64_t(r.kind); e.evidence.source_epoch=r.epoch;
    e.evidence.producer_seq=r.receive_seq; // MODEL sequence, never physical claim.
    e.evidence.measured_ns=time; e.evidence.received_ns=r.received_ns;
    e.evidence.lease_until_ns=add(time,core_.config.sample_age_max_ns);
    e.evidence.quality=MX5_DR_MODEL; e.evidence.freshness=MX5_DR_MODEL_TIME;
    status_.uncertainties|=PHYSICAL_CALIBRATION_MODEL;
    if (r.kind==WHEELS) {
        e.kind=SPEED_EVENT; double kmh=0, wheels[4];
        for (unsigned i=0;i<4;++i) {
            if (r.raw[i]>40000) return fault(PIPELINE_BAD_INPUT);
            double wheel=r.raw[i]*profile_.wheel_kmh_per_count+profile_.wheel_zero_kmh;
            // A fused decode of the standstill count (10000) can leave a residual.
            // Snap less than a billionth of one wheel count (1e-11 km/h) to zero.
            if (std::fabs(wheel)<1e-9*profile_.wheel_kmh_per_count) wheel=0.0;
            if (wheel<0) return fault(PIPELINE_BAD_INPUT);
            kmh+=wheel*0.25; wheels[i]=wheel/3.6;
        }
        e.value=kmh/3.6;
        double low=wheels[0],high=wheels[0];
        for (unsigned j=1;j<4;++j) {
            if (wheels[j]<low) low=wheels[j];
            if (wheels[j]>high) high=wheels[j];
        }
        e.wheel_spread=high-low;e.wheel_max=high;
        e.front_diff=wheels[0]-wheels[1];e.front_low=wheels[0]<wheels[1]?wheels[0]:wheels[1];
        e.front_mean=(wheels[0]+wheels[1])*0.5;e.rear_mean=(wheels[2]+wheels[3])*0.5;
        unsigned stopped=0;
        double moving_low=std::numeric_limits<double>::max(),moving_high=0,moving_sum=0;
        for(unsigned j=0;j<4;++j) {
            if(wheels[j]<=0.05)++stopped;
            else {
                moving_sum+=wheels[j];
                if(wheels[j]<moving_low)moving_low=wheels[j];
                if(wheels[j]>moving_high)moving_high=wheels[j];
            }
        }
        const double moving_tolerance=moving_sum/3*0.05;
        e.wheel_zero_conflict=stopped==1&&moving_low>=2.0&&
            moving_high-moving_low<=(moving_tolerance>0.3?moving_tolerance:0.3);
        // Yaw rail policy: any wheel above EXACTLY zero is moving (the BETA
        // stop definition, G3Motion), judged at the newest enqueued event.
        rail_wheel_time_=time; rail_wheel_moving_=high>0.0;
        gyro_bias_.wheels(time,r.received_ns,r.source_mono_ms!=0,wheels);
    } else if (r.kind==REVERSE) {
        e.kind=REVERSE_EVENT;
        if (profile_.reverse_forward_value<0 || profile_.reverse_reverse_value<0 ||
            profile_.reverse_forward_value==profile_.reverse_reverse_value)
            return fault(PIPELINE_BAD_INPUT);
        if (r.reverse==profile_.reverse_forward_value) e.value=0;
        else if (r.reverse==profile_.reverse_reverse_value) e.value=1;
        else return fault(PIPELINE_BAD_INPUT);
        status_.uncertainties|=REVERSE_ENUM_MODEL|REVERSE_LATCH_MODEL;
        // Change-only producer: the state holds until the next message.
        if(reverse_latch_)e.evidence.lease_until_ns=UINT64_MAX;
    } else {
        // VIP adds 12-bit samples into a wrapping u16 sum and a u8 count.
        // If adding one modulus still fits that many samples, this payload
        // cannot distinguish a small mean from a wrapped large sum.
        if (!r.count || r.count>255 ||
            uint32_t(r.raw[0])+65536U<=uint32_t(r.count)*4095U)
            return fault(PIPELINE_BAD_INPUT);
        // Passing this bound does not rule out count wrap, skipped inputs,
        // stale samples or invalid constituents; this remains MODEL-only.
        unsigned mean=unsigned(r.raw[0])/r.count;
        // Yaw rail (validation/YAW_SATURATION_FIX_2026-10-12.md). The VIP sums
        // 0xFFF samples (it drops only 0xFFE), so a truncated mean of
        // 4094/4095 is a window at the upper rail and 0 one at the lower
        // rail; the value cannot tell saturation from the init marker.
        // Policy 0 (and every pipeline without BETA) keeps the upper-rail
        // reset and integrates the lower rail as before. Policy 1 decides
        // by the newest wheel event (fresh within the sample age): moving =
        // saturation, integrate the rail rate (the BETA core budgets the
        // excess); all four wheels exactly zero = init marker, a zero-rotation
        // hold (no reset, the value is not integrated); no fresh wheel event =
        // unknown, the upper-rail reset as before (a lower rail is then kept
        // as an ordinary window, as before).
        unsigned rail=YAW_RAIL_NONE;
        if (beta_enabled_&&beta_.yaw_rail_policy==1&&(mean>=4094||mean==0)) {
            const bool fresh=rail_wheel_time_&&
                (rail_wheel_time_>time?rail_wheel_time_-time:time-rail_wheel_time_)<=
                core_.config.sample_age_max_ns;
            if (fresh) {
                rail=rail_wheel_moving_?YAW_RAIL_MOVING:YAW_RAIL_HOLD;
                ++(rail==YAW_RAIL_MOVING?yaw_rail_.moving:yaw_rail_.parked);
            } else if (mean>=4094) ++yaw_rail_.reset;
        }
        if (mean>=4094&&rail==YAW_RAIL_NONE) return fault(PIPELINE_BAD_INPUT);
        if (!last_yaw_time_) { last_yaw_time_=time; return PIPELINE_WAITING; }
        if (time==last_yaw_time_) return PIPELINE_WAITING;
        if (time-last_yaw_time_>core_.config.sample_age_max_ns) return fault(PIPELINE_MISSING_SENSOR);
        // Integer division truncates up to (count-1)/count of a count; with a
        // noisy sensor that is a ~0.4-count zero shift, with a constant input a
        // rate-dependent bias. Keep the exact mean for every rate.
        const double exact=double(r.raw[0])/double(r.count);
        // An init marker never reaches the stationary zero learner (its next
        // window then starts a new run: GyroBias continuity check).
        if (rail!=YAW_RAIL_HOLD)
            gyro_bias_.yaw(last_yaw_time_,time,r.received_ns,r.source_mono_ms!=0,exact);
        e.kind=YAW_EVENT; e.time=last_yaw_time_; e.window_end=time;
        e.value=(exact-profile_.yaw_zero)*profile_.yaw_rad_per_count;
        e.raw=uint16_t(mean); e.mean_counts=exact; e.count=r.count; last_yaw_time_=time;
        e.yaw_rail=rail;
        if (rail==YAW_RAIL_MOVING) yaw_rail_.rail_s+=double(e.window_end-e.time)/1e9;
        status_.uncertainties|=YAW_WINDOW_MODEL;
    }
    return insert(e);
}
PipelineResult Pipeline::enqueue_position(const adapter::Observation& o) {
    if (o.kind!=adapter::Observation::POSITION) return PIPELINE_BAD_INPUT;
    // The adapter can have captured this callback before an independent
    // worker fault invalidated its generation. Ignore it only if the old
    // calculator has already been retired and no replacement seed is queued.
    if(!model_&&owns_qualified_revoker()&&o.prediction_generation&&
       o.prediction_generation<context().generation) {
        // A callback already consumed by this calculator is a source replay,
        // not merely delayed work from the retired generation. Discarded
        // callbacks do not advance this watermark: concurrent old callbacks
        // can arrive out of order and none can alter the retired calculator.
        if(!o.call_sequence||!o.mono_ns||
           o.call_sequence<=qualified_observed_position_call_sequence_)
            return fault(PIPELINE_BAD_INPUT);
        // Retain negative evidence even if a live candidate must be faulted:
        // a direct caller can otherwise re-seed the same source/session using
        // an earlier anchor after the old callback has been discarded.
        qualified_stale_position_cutoff_ns_=max64(qualified_stale_position_cutoff_ns_,o.mono_ns);
        qualified_stale_position_call_sequence_=max64(qualified_stale_position_call_sequence_,
                                                      o.call_sequence);
        // Even without a published snapshot, ACTIVE/READY may become eligible
        // after another sensor interval. A delayed GPS decision cannot be
        // ignored across that live seed. A queued anchor can revive a retired
        // calculator before this old callback would otherwise be consumed.
        if(!qualified_retired_)return fault(PIPELINE_BAD_INPUT);
        for(size_t j=0;j<size_;++j)
            if(queue_[j].kind==ANCHOR_EVENT||
               (queue_[j].kind==POSITION_EVENT&&queue_[j].observation.position.mode!=0))
                return fault(PIPELINE_BAD_INPUT);
        // The observer clock is not producer measurement time. These retained
        // boundaries can veto later input, never qualify a new anchor.
        ++status_.rejected;status_.result=PIPELINE_STALE_INPUT;return PIPELINE_STALE_INPUT;
    }
    if(!model_&&owns_qualified_revoker()&&
       ((qualified_stale_position_cutoff_ns_&&
         o.mono_ns<=qualified_stale_position_cutoff_ns_)||
        (qualified_stale_position_call_sequence_&&
         o.call_sequence<=qualified_stale_position_call_sequence_)))
        return fault(PIPELINE_BAD_INPUT);
    Event e=Event(); e.kind=POSITION_EVENT; e.time=e.received=o.mono_ns; e.observation=o;
    return insert(e);
}
PipelineResult Pipeline::enqueue_anchor(const mx5_dr_anchor& a,uint64_t received,
                                        uint64_t position_call_sequence) {
    if (model_) return PIPELINE_BAD_INPUT;
    if(owns_qualified_revoker()&&a.context.generation&&
       a.context.generation<context().generation) {
        // Direct qualified callers must not keep an ACTIVE or queued seed
        // after an old anchor is rejected. The worker also treats BAD_INPUT
        // as fatal, but the Pipeline itself owns publication revocation.
        if(!qualified_retired_)return fault(PIPELINE_BAD_INPUT);
        for(size_t j=0;j<size_;++j)
            if(queue_[j].kind==ANCHOR_EVENT||
               (queue_[j].kind==POSITION_EVENT&&queue_[j].observation.position.mode!=0))
                return fault(PIPELINE_BAD_INPUT);
        ++status_.rejected;status_.result=PIPELINE_BAD_INPUT;return PIPELINE_BAD_INPUT;
    }
    if(owns_qualified_revoker()&&
       ((qualified_stale_position_cutoff_ns_&&
         a.measured_ns<=qualified_stale_position_cutoff_ns_)||
        (qualified_stale_position_call_sequence_&&
         position_call_sequence<=qualified_stale_position_call_sequence_)))
        return fault(PIPELINE_BAD_INPUT);
    if(owns_qualified_revoker()&&!position_call_sequence)return fault(PIPELINE_BAD_INPUT);
    if(owns_qualified_revoker()&&
       position_call_sequence<=qualified_observed_position_call_sequence_) {
        ++status_.rejected;status_.result=PIPELINE_BAD_INPUT;return PIPELINE_BAD_INPUT;
    }
    Event e=Event(); e.kind=ANCHOR_EVENT; e.time=a.measured_ns; e.received=received;
    e.anchor=a;e.anchor_call_sequence=position_call_sequence;
    return insert(e);
}
PipelineResult Pipeline::enqueue_speed(const mx5_dr_evidence& v,double speed) {
    if (model_) return PIPELINE_BAD_INPUT;
    Event e=Event(); e.kind=SPEED_EVENT; e.time=v.measured_ns; e.received=v.received_ns;
    e.evidence=v; e.value=speed; return insert(e);
}
PipelineResult Pipeline::enqueue_yaw(const mx5_dr_evidence& v,double yaw,uint16_t raw,
        uint16_t count,uint64_t begin,uint64_t end) {
    if (model_) return PIPELINE_BAD_INPUT;
    if (begin>=end||v.received_ns<end) return fault(PIPELINE_BAD_INPUT);
    if (status_.have_yaw&&begin<yaw_.window_end&&end>yaw_.time)
        return fault(PIPELINE_BAD_INPUT);
    for (size_t j=0;j<size_;++j)
        if (queue_[j].kind==YAW_EVENT&&begin<queue_[j].window_end&&end>queue_[j].time)
            return fault(PIPELINE_BAD_INPUT);
    Event e=Event(); e.kind=YAW_EVENT; e.time=begin; e.received=v.received_ns;
    e.evidence=v; e.value=yaw; e.raw=raw; e.mean_counts=double(raw); e.count=count; e.window_end=end;
    return insert(e);
}
PipelineResult Pipeline::enqueue_reverse(const mx5_dr_evidence& v,int reverse) {
    if (model_) return PIPELINE_BAD_INPUT;
    Event e=Event(); e.kind=REVERSE_EVENT; e.time=v.measured_ns; e.received=v.received_ns;
    e.evidence=v; e.value=reverse; return insert(e);
}
PipelineResult Pipeline::control(mx5_dr_control_kind kind,uint64_t observed_generation) {
    mx5_dr_context x=context();
    if (x.generation==UINT64_MAX || position_seq_==UINT64_MAX) return fault(PIPELINE_BAD_INPUT);
    // A bound qualified worker must use the adapter's observed generation.
    // Local increments could later alias a real adapter transition.
    if (!model_&&owns_qualified_revoker()&&!observed_generation)
        return fault(PIPELINE_BAD_INPUT);
    if (!model_&&observed_generation) {
        // The adapter revokes on every raw mode transition, including GPS
        // quality changes which leave this calculator READY. Its captured
        // generation may therefore advance by more than our control count.
        if(observed_generation<=x.generation)return fault(PIPELINE_BAD_INPUT);
        x.generation=observed_generation;
    } else {
        // MODEL identity (and the original untagged normalized test API) is
        // local. An adapter observation never qualifies a MODEL estimate.
        ++x.generation;
    }
    ++position_seq_;
    status_.core_result=mx5_dr_control(&core_,kind,x,position_seq_);
    if(!model_&&kind!=MX5_DR_GAP)qualified_anchor_paired_=false;
    clear_history();
    // GAP before the first qualified anchor is an expected absence of a
    // solution. The core has accepted and recorded the newer generation; no
    // candidate exists to retire again.
    if (!model_&&kind==MX5_DR_GAP&&status_.core_result==MX5_DR_E_NO_SEED)
        return PIPELINE_NO_ANCHOR;
    return status_.core_result==MX5_DR_OK?PIPELINE_OK:reject_core(PIPELINE_NO_ANCHOR);
}
void Pipeline::clear_history() {
    wheel_history_.size=wheel_history_.next=reverse_history_.size=reverse_history_.next=0;
}
void Pipeline::remember(SensorHistory& history,const Event& e) {
    SensorRecord& record=history.records[history.next];
    record.time=e.time;record.received=e.received;
    record.lease=e.evidence.lease_until_ns;record.value=e.value;
    record.spread=e.wheel_spread;record.wheel_max=e.wheel_max;
    history.next=(history.next+1)%HISTORY_CAPACITY;
    if(history.size<HISTORY_CAPACITY)++history.size;
}
const Pipeline::SensorRecord* Pipeline::causal(const SensorHistory& history,uint64_t time) const {
    // Drain consumes each stream chronologically. Select the latest eligible
    // evidence first; its value must not influence which record is selected.
    for(size_t j=0;j<history.size;++j) {
        const SensorRecord& record=history.records[(history.next+HISTORY_CAPACITY-1-j)%HISTORY_CAPACITY];
        if(record.time<=time&&record.received<=time&&record.lease>=time&&
           time-record.time<=core_.config.sample_age_max_ns)return &record;
    }
    return 0;
}
bool Pipeline::valid_gps_position(const adapter::Observation& o) const {
    const adapter::PositionInput& p=o.position;
    return (p.mode==1||p.mode==2)&&p.utc_seconds&&p.utc_seconds<=UINT64_MAX/1000000000ULL &&
        finite(p.latitude_deg)&&std::fabs(p.latitude_deg)<85 &&
        finite(p.longitude_deg)&&std::fabs(p.longitude_deg)<=180 &&
        finite(p.velocity_kmh)&&p.velocity_kmh>=0&&p.velocity_kmh<=360;
}
bool Pipeline::good_fix(const adapter::Observation& o) const {
    const adapter::PositionInput& p=o.position;
    return valid_gps_position(o)&&finite(p.heading_deg)&&p.heading_deg>=0&&p.heading_deg<360 &&
        p.velocity_kmh>=1.8;
}
bool Pipeline::can_keep_stationary_heading(const adapter::Observation& o) const {
    // A stopped GPS fix cannot establish travel heading. It may leave a prior
    // READY prediction alone only when continuous sensor coverage still carries
    // that heading and the GPS position agrees with its existing MODEL budget.
    // This does not seed from GPS, reset elapsed time, or apply a calibration.
    if(!model_||!valid_gps_position(o)||o.position.velocity_kmh>=1.8 ||
       !core_.seeded||!core_.have_interval||core_.estimate.state!=MX5_DR_READY ||
       core_.estimate.frontier_ns!=o.mono_ns ||
       !status_.have_speed||!status_.have_yaw||!reverse_known() ||
       std::fabs(core_.last_interval.yaw_rad_s)>core_.config.stop_yaw_max_rad_s)
        return false;
    // The worker can already have consumed newer transport samples received
    // after GPS. Use retained causal evidence, including a causal braking
    // endpoint at GPS time; never refresh its original measurement or lease.
    SensorRecord latched;
    const SensorRecord* speed=causal(wheel_history_,o.mono_ns);
    const SensorRecord* reverse=reverse_at(o.mono_ns,&latched);
    if(!speed||!reverse||speed->wheel_max>0.05)return false;
    const uint64_t anchor_utc=core_.anchor.utc_ns/1000000000ULL;
    if(o.position.utc_seconds<anchor_utc ||
       o.position.utc_seconds-anchor_utc>
           (o.mono_ns-core_.anchor.measured_ns)/1000000000ULL+2)
        return false;
    double longitude=o.position.longitude_deg-core_.estimate.longitude_deg;
    if(longitude>180)longitude-=360;
    if(longitude< -180)longitude+=360;
    const double north=(o.position.latitude_deg-core_.estimate.latitude_deg)*111320;
    const double east=longitude*111320*std::cos((o.position.latitude_deg+
        core_.estimate.latitude_deg)*0.5*PI/180);
    return std::sqrt(north*north+east*east)<=
        core_.estimate.error_budget_m+profile_.anchor_error_m;
}
PipelineResult Pipeline::apply_position(const adapter::Observation& o) {
    const int mode=o.position.mode;
    if(!model_&&owns_qualified_revoker()) {
        if(!o.call_sequence||o.call_sequence<=qualified_observed_position_call_sequence_)
            return fault(PIPELINE_BAD_INPUT);
        qualified_observed_position_call_sequence_=o.call_sequence;
        if(mode==1||mode==2) {
            // A mode generation may stay unchanged across many GPS fixes.
            // Only the verified anchor explicitly tied to this callback can
            // authorize its next gap; an earlier READY seed cannot do so.
            const bool paired=qualified_anchor_call_sequence_==o.call_sequence&&
                o.call_sequence>last_qualified_position_call_sequence_&&
                core_.seeded&&core_.estimate.state==MX5_DR_READY&&
                o.prediction_generation==context().generation;
            if(!paired) {
                ++status_.rejected;++status_.unpaired_positions;
                if(core_.seeded) {
                    if(!retire_qualified())return PIPELINE_BAD_INPUT;
                }
                status_.result=PIPELINE_NO_ANCHOR;
                return PIPELINE_NO_ANCHOR;
            }
            last_qualified_position_call_sequence_=o.call_sequence;
            qualified_anchor_call_sequence_=0;
            qualified_anchor_paired_=true;
        } else if(mode==0&&core_.seeded&&!qualified_anchor_paired_) {
            // An anchor by itself is not an adapter GPS decision. Never
            // activate it merely because a later GAP has a newer generation.
            ++status_.rejected;++status_.unpaired_positions;
            if(!retire_qualified())return PIPELINE_BAD_INPUT;
            status_.result=PIPELINE_NO_ANCHOR;
            return PIPELINE_NO_ANCHOR;
        }
    }
    // After invalidate(), the adapter keeps its new generation through
    // same-mode callbacks. A reset qualified calculator is already unseeded;
    // do not ask the core for another transition with that same generation.
    if (!model_&&owns_qualified_revoker()&&!core_.seeded&&position_mode_==-1&&
        (mode==0||mode==3)&&o.prediction_generation==context().generation) {
        position_mode_=mode;return PIPELINE_OK;
    }
    if (mode==3) {
        gps_wheel_.unavailable(); have_fix_=false;
        if (position_mode_!=3) {
            const uint64_t faults=status_.resets;
            const PipelineResult r=control(MX5_DR_NATIVE_POSITION,o.prediction_generation);
            if (status_.resets!=faults) return r;
        }
        position_mode_=3; return PIPELINE_OK;
    }
    if (mode==0) {
        gps_wheel_.unavailable();
        if (position_mode_!=0) { position_mode_=0; return control(MX5_DR_GAP,o.prediction_generation); }
        return PIPELINE_OK;
    }
    // Select the samples for this GPS decision before GPS_RETURN discards the
    // old prediction history. Only these values survive that single decision;
    // no sample time/lease is rewritten or copied into the next history.
    GpsAnchorSupport support=GpsAnchorSupport();
    if(model_&&good_fix(o)) {
        SensorRecord latched;
        const SensorRecord* wheel=causal(wheel_history_,o.mono_ns);
        const SensorRecord* reverse=reverse_at(o.mono_ns,&latched);
        if(wheel) {
            support.wheel_time_ns=wheel->time;support.wheel_received_ns=wheel->received;
            support.wheel_lease_ns=wheel->lease;support.wheel_speed_mps=wheel->value;
            support.wheel_spread_mps=wheel->spread;
        }
        if(reverse) {
            support.reverse_time_ns=reverse->time;support.reverse_received_ns=reverse->received;
            support.reverse_lease_ns=reverse->lease;support.reverse=int(reverse->value);
        }
    }
    if (position_mode_==0||position_mode_==3) {
        const uint64_t faults=status_.resets;
        // A qualified anchor can already have applied this GPS_RETURN (anchors
        // sort before a POSITION with the same time, or carry an earlier
        // measurement time). Its READY seed must survive the matching observed
        // control. A different generation or an ACTIVE estimate still revokes.
        const bool anchored_return=!model_&&(mode==1||mode==2)&&core_.seeded&&
            core_.estimate.state==MX5_DR_READY&&o.prediction_generation&&
            o.prediction_generation==context().generation;
        if(!anchored_return) {
            const PipelineResult r=control(MX5_DR_GPS_RETURN,o.prediction_generation);
            if (status_.resets!=faults) return r;
        }
        have_fix_=false; gps_wheel_.unavailable();
    }
    position_mode_=mode;
    if (!model_) return PIPELINE_OK;
    if (!good_fix(o)) {
        if(can_keep_stationary_heading(o)) {
            gps_wheel_.unavailable(); have_fix_=false;
            return PIPELINE_WAITING;
        }
        gps_wheel_.unavailable(GPS_GATE_BAD_FIX);
        have_fix_=false; control(MX5_DR_DISABLE); return PIPELINE_NO_ANCHOR;
    }
    // GPS travel bearing can be converted to body heading only with reverse
    // evidence already received by this fix and still within its original
    // bounded lease. A later reverse callback cannot repair a prior anchor.
    if (!reverse_known() || !support.reverse_time_ns) {
        gps_wheel_.unavailable(GPS_GATE_REVERSE);
        have_fix_=false; control(MX5_DR_DISABLE); return PIPELINE_NO_ANCHOR;
    }
    bool consistent=false;
    if (gps_wheel_.status().enabled) {
        consistent=gps_wheel_.fix(o,support);
        if (!consistent) {
            // Faster callbacks retain the one-second pair baseline. Actual
            // rejection revokes READY before a subsequent GPS gap.
            if (gps_wheel_.gate()!=GPS_GATE_WAITING) control(MX5_DR_DISABLE);
            return PIPELINE_NO_ANCHOR;
        }
    } else {
        if (!have_fix_) {
            previous_fix_=o; have_fix_=true;
            return PIPELINE_NO_ANCHOR;
        }
        if (o.mono_ns>previous_fix_.mono_ns &&
            o.mono_ns-previous_fix_.mono_ns<=2000000000ULL &&
            o.position.utc_seconds>=previous_fix_.position.utc_seconds) {
            const double dt=double(o.mono_ns-previous_fix_.mono_ns)/1e9;
            const double n=(o.position.latitude_deg-previous_fix_.position.latitude_deg)*111320;
            const double e=(o.position.longitude_deg-previous_fix_.position.longitude_deg)*
                           111320*std::cos(o.position.latitude_deg*PI/180);
            consistent=std::sqrt(n*n+e*e)<=100*dt+20;
        }
        previous_fix_=o;
        if (!consistent) {
            // A rejected pair must not leave an older READY seed available
            // for the next gap, or reuse this rejected endpoint as a baseline.
            have_fix_=false; control(MX5_DR_DISABLE);
            return PIPELINE_NO_ANCHOR;
        }
    }
    if (position_seq_==UINT64_MAX) return fault(PIPELINE_BAD_INPUT);
    mx5_dr_anchor a=mx5_dr_anchor(); a.context=context(); a.anchor_id=++position_seq_;
    a.position_seq=position_seq_; a.measured_ns=o.mono_ns;
    a.utc_ns=o.position.utc_seconds*1000000000ULL;
    a.latitude_deg=o.position.latitude_deg; a.longitude_deg=o.position.longitude_deg;
    a.body_heading_rad=o.position.heading_deg*PI/180;
    // Travel heading becomes body heading only under this stated model. Reverse
    // evidence was checked against the anchor above; reverse rotates by pi.
    if (support.reverse==1) a.body_heading_rad=std::fmod(a.body_heading_rad+PI,2*PI);
    a.position_error_m=profile_.anchor_error_m; a.heading_error_rad=profile_.heading_error_rad;
    a.quality=MX5_DR_MODEL;
    status_.uncertainties|=GPS_TIME_HEADING_MODEL;
    status_.core_result=mx5_dr_seed(&core_,&a);
    if (status_.core_result==MX5_DR_OK) {
        wheel_conflict_since_=0;
        gyro_bias_.apply_at_anchor(o.mono_ns); gps_wheel_.apply_at_anchor(o.mono_ns);
    }
    return status_.core_result==MX5_DR_OK?PIPELINE_OK:PIPELINE_CORE_REJECTED;
}
PipelineResult Pipeline::advance(uint64_t end) {
    // The BETA core never changes the MODEL result: when only BETA is seeded,
    // every obstacle disables BETA and returns the MODEL's original OK.
    const bool beta_only=!core_.seeded&&beta_enabled_&&beta_core_.seeded;
    if (!core_.seeded) wheel_conflict_since_=0;
    if (!core_.seeded&&!beta_only) return PIPELINE_OK;
    if (core_.seeded&&beta_enabled_&&beta_core_.seeded&&
        beta_core_.estimate.frontier_ns!=core_.estimate.frontier_ns) beta_control(MX5_DR_DISABLE);
    // Rule F (v3): a BETA-only core never stays seeded while the reverse state
    // is unknown and not assumed, even when nothing is due (end <= frontier):
    // a real message drained at the frontier must not find it still seeded.
    if (beta_only&&!(reverse_known()||reverse_assumed())) { beta_control(MX5_DR_DISABLE); return PIPELINE_OK; }
    const uint64_t frontier=core_.seeded?core_.estimate.frontier_ns:beta_core_.estimate.frontier_ns;
    if(end<=frontier)return PIPELINE_OK;
    uint64_t begin=frontier;
    // Rule F: only a BETA-only integration may use the assumed forward state;
    // a seeded MODEL core needs the real latch as before.
    const bool assumed=beta_only&&reverse_assumed();
    if (!status_.have_speed||!status_.have_yaw||!(reverse_known()||assumed)||
        yaw_.time>begin || yaw_.window_end<end) {
        if (beta_only) { beta_control(MX5_DR_DISABLE); return PIPELINE_OK; }
        return PIPELINE_WAITING;
    }
    const double yaw_rate=model_?event_rate(yaw_,gyro_bias_.status().active_zero):yaw_.value;
    // BETA rule 4: the fixed profile zero, never the stationary auto-bias.
    const double beta_rate=event_rate(yaw_,beta_.yaw_zero);
    // Do not apply the straight GPS-training wheel-spread gate to cornering.
    // This narrower MODEL contradiction needs exactly one stopped wheel, three
    // agreeing moving wheels, and the yaw window for this integration interval.
    // Require fresh conflicting wheel events across a full allowed sensor-age
    // interval, so a brief staggered update while braking does not revoke DR.
    if (beta_only) {
        if(speed_.wheel_zero_conflict&&std::fabs(beta_rate)<=0.03) {
            if(!beta_conflict_since_)beta_conflict_since_=begin;
            if(speed_.time>beta_conflict_since_&&
               speed_.time-beta_conflict_since_>beta_core_.config.sample_age_max_ns) {
                beta_control(MX5_DR_DISABLE); return PIPELINE_OK;
            }
        } else beta_conflict_since_=0;
    } else {
        beta_conflict_since_=0;
        if(model_&&speed_.wheel_zero_conflict&&std::fabs(yaw_rate)<=0.03) {
            if(!wheel_conflict_since_)wheel_conflict_since_=begin;
            if(speed_.time>wheel_conflict_since_&&
               speed_.time-wheel_conflict_since_>core_.config.sample_age_max_ns)
                return fault(PIPELINE_BAD_INPUT);
        } else wheel_conflict_since_=0;
    }
    while (begin<end) {
        if (interval_seq_==UINT64_MAX) {
            if (beta_only) { beta_control(MX5_DR_DISABLE); return PIPELINE_OK; }
            status_.core_result=MX5_DR_E_SEQUENCE;
            return reject_core(PIPELINE_CORE_REJECTED);
        }
        mx5_dr_interval i=mx5_dr_interval(); i.context=context(); i.interval_seq=++interval_seq_;
        const uint64_t step_max=core_.seeded?core_.config.interval_max_ns:beta_core_.config.interval_max_ns;
        i.start_ns=begin; i.end_ns=min64(end,add(begin,step_max));
        mx5_dr_evidence reverse=reverse_.evidence;
        if (reverse_latch_&&!latch_evidence(i.start_ns,&reverse,assumed)) {
            if (beta_only) { beta_control(MX5_DR_DISABLE); return PIPELINE_OK; }
            return PIPELINE_WAITING;
        }
        i.received_ns=max64(i.end_ns,max64(speed_.received,max64(yaw_.received,
            reverse_latch_?reverse.received_ns:reverse_.received)));
        if (core_.have_interval) i.received_ns=max64(i.received_ns,core_.last_interval.received_ns);
        i.speed=speed_.evidence; i.yaw=yaw_.evidence; i.reverse=reverse;
        // Without the latch, reverse is held only within the original event's
        // bounded lease. Successful wheel/yaw traffic never refreshes reverse
        // evidence. The MODEL latch restates its unchanged state per interval.
        // Convert at consumption: a fresh anchor may switch zero while this
        // window (or a future queued window) was received with the old zero.
        i.speed_mps=speed_.value*(model_?gps_wheel_.status().active_scale:1.0);
        i.yaw_rad_s=yaw_rate;
        i.reverse_active=reverse_latch_?latch_value_:int(reverse_.value);
        i.raw_yaw=yaw_.raw; i.yaw_count=yaw_.count;
        i.yaw_is_mean=1; i.yaw_window_start_ns=yaw_.time; i.yaw_window_end_ns=yaw_.window_end;
        beta_step(i,beta_rate);
        if (core_.seeded) {
            status_.core_result=mx5_dr_step(&core_,&i);
            if (status_.core_result!=MX5_DR_OK) return reject_core(PIPELINE_CORE_REJECTED);
            ++status_.intervals;
        } else if (!(beta_enabled_&&beta_core_.seeded)) return PIPELINE_OK;
        begin=i.end_ns;
    }
    return PIPELINE_OK;
}
void Pipeline::clear_latch() {
    latch_valid_=false; latch_value_=0;
    latch_time_=latch_received_=latch_epoch_=0;
    // Rule F: everything that clears the real latch also ends the assumption
    // and its candidate run; it is re-derived by the same rule afterwards.
    assumed_forward_=false; assumed_time_=assumed_epoch_=0; af_count_=0; af_last_ns_=0;
}
bool Pipeline::reverse_known() const {
    return reverse_latch_?latch_valid_:status_.have_reverse;
}
const Pipeline::SensorRecord* Pipeline::reverse_at(uint64_t time,SensorRecord* latched) const {
    if (!reverse_latch_) return causal(reverse_history_,time);
    if (!latch_valid_||latch_time_>time||latch_received_>time) return 0;
    latched->time=latch_time_; latched->received=latch_received_;
    latched->lease=UINT64_MAX; latched->value=latch_value_;
    latched->spread=0; latched->wheel_max=0;
    return latched;
}
const Pipeline::SensorRecord* Pipeline::beta_reverse_at(uint64_t time,SensorRecord* latched) const {
    if (!reverse_latch_||latch_valid_||!assumed_forward_) return reverse_at(time,latched);
    if (assumed_time_>time) return 0;
    latched->time=latched->received=assumed_time_;
    latched->lease=UINT64_MAX; latched->value=0;
    latched->spread=0; latched->wheel_max=0;
    return latched;
}
bool Pipeline::latch_evidence(uint64_t start,mx5_dr_evidence* out,bool allow_assumed) {
    // MODEL claim (REVERSE_LATCH_MODEL): the change-only producer's last state
    // still holds at this interval start. A fresh local sequence per interval
    // keeps the core's ordering, age and lease checks unchanged. Rule F (BETA
    // only): without a real latch the assumed forward state, from the time of
    // its last qualifying fix, in the same raw source epoch, so a later real
    // message continues the evidence sequence.
    uint64_t time=latch_time_,received_at=latch_received_,epoch=latch_epoch_;
    if (!latch_valid_) {
        if (!allow_assumed||!assumed_forward_||!assumed_epoch_) return false;
        time=received_at=assumed_time_; epoch=assumed_epoch_;
    }
    if (time>start||latch_seq_==UINT64_MAX) return false;
    const uint64_t received=max64(start,received_at);
    if (received-start>core_.config.sample_age_max_ns) return false;
    mx5_dr_evidence e=mx5_dr_evidence();
    e.source_id=uint64_t(REVERSE); e.source_epoch=epoch; e.producer_seq=++latch_seq_;
    e.measured_ns=start; e.received_ns=received; e.lease_until_ns=UINT64_MAX;
    e.quality=MX5_DR_MODEL; e.freshness=MX5_DR_MODEL_TIME;
    *out=e; return true;
}
bool Pipeline::enable_beta(const runtime::BetaProfile& p) {
    if (!configured_||!model_||!reverse_latch_) return false;
    const double values[]={p.anchor_error_m,p.heading_error_rad,p.yaw_error_rad_s,p.speed_error_mps,
        p.anchor_speed_min_kmh,p.anchor_speed_max_kmh,p.previous_speed_min_kmh,p.course_step_max_deg,
        p.yaw_quiet_max_rad_s,p.wheel_gps_speed_max_diff_kmh,p.yaw_zero,p.rotation_budget_per_rad,
        p.heading_budget_max_rad,p.accuracy_max_m,p.utc_mono_tolerance_s,p.anchor_hdop_max,
        p.displacement_ratio_min,p.displacement_ratio_max,p.reverse_suspect_kmh,
        p.course_weight_kmh,p.course_innovation_rad,p.course_correction_rad,p.position_slack_m};
    for (size_t j=0;j<sizeof values/sizeof values[0];++j)
        if (!finite(values[j])||values[j]<0) return false;
    if (p.anchor_speed_min_kmh<1.8||p.anchor_speed_max_kmh<p.anchor_speed_min_kmh||
        !p.yaw_quiet_window_ns||!p.fix_pair_max_ns||!p.lease_ns||!p.utc_step_max_s||
        !(p.anchor_hdop_max>0)||!(p.displacement_ratio_min>0)||
        p.displacement_ratio_max<p.displacement_ratio_min||!p.reverse_suspect_ns||
        !(p.course_weight_kmh>0)||!(p.course_innovation_rad>0)||
        !(p.course_correction_rad>0)||!(p.position_slack_m>0)||
        (p.continuous_anchor&&!(p.wheel_gps_speed_max_diff_kmh>0))||p.yaw_rail_policy>1) return false;
    const mx5_dr_config c=runtime::beta_core_config(p);
    mx5_dr_core probe;
    if (mx5_dr_init_model(&probe,&c,context())!=MX5_DR_OK) return false;
    beta_=p; beta_enabled_=true; reset_beta(context());
    return beta_core_.configured!=0;
}
void Pipeline::fence_beta() {
    if (!beta_enabled_) return;
    // Next generation of the BETA core's own context (identity only grows).
    mx5_dr_context x=beta_core_.configured?beta_core_.estimate.context:context();
    if (x.generation<UINT64_MAX) ++x.generation;
    reset_beta(x);
}
void Pipeline::reset_beta(mx5_dr_context x) {
    beta_have_prev_=false; beta_prev_=adapter::Observation(); beta_mode_=-1; beta_core_failure_=MX5_DR_OK;
    beta_position_seq_=0; beta_conflict_since_=0; beta_rotation_rad_=0; beta_rotation_budget_m_=0;
    beta_streak_=false; beta_streak_mono_=beta_streak_utc_=0;
    beta_reverse_suspect_=false; beta_reverse_fast_since_=0;
    beta_yaw_size_=beta_yaw_next_=0;
    beta_have_heading_ref_=false; beta_resync_count_=0; beta_resync_innovation_=0; beta_resync_ns_=0;
    beta_fix_ns_=0; beta_fix_agrees_=false; beta_pending_entry_=BETA_GATE_WAITING;
    park_wheel_reject_ns_=0;
    af_count_=0; af_last_ns_=0;  // rule F run (the assumption itself stays like the latch)
    wheel_ep_.active=false;      // v1.0.7: the outage record stays, its integration ends
    tunnel_.mode=TUNNEL_OFF;     // the lock ends with the outage (its record stays)
    tunnel_fix_ns_=tunnel_fix_utc_=0;
    end_assumed_origin(false);   // the seed is gone (unconfirmed: G3 taint ends)
    if (!beta_enabled_) return;
    const mx5_dr_config c=runtime::beta_core_config(beta_);
    beta_core_result_=mx5_dr_init_model(&beta_core_,&c,x);
    beta_gate_=beta_core_result_==MX5_DR_OK?BETA_GATE_WAITING:BETA_GATE_CORE;
}
mx5_dr_result Pipeline::beta_control(mx5_dr_control_kind kind) {
    if (!beta_enabled_||!beta_core_.configured) return MX5_DR_E_CONFIG;
    mx5_dr_context x=beta_core_.estimate.context;
    if (x.generation==UINT64_MAX||beta_position_seq_==UINT64_MAX) {
        // Exhausted local identity: keep the core configured but unseeded.
        beta_core_.seeded=0; beta_core_.estimate.state=MX5_DR_INVALID;
        beta_core_result_=MX5_DR_E_SEQUENCE; return beta_core_result_;
    }
    ++x.generation; ++beta_position_seq_;
    // Any control but the outage start ends a tunnel lock (GPS return,
    // native position, disable).
    if (kind!=MX5_DR_GAP) tunnel_.mode=TUNNEL_OFF;
    if (kind==MX5_DR_DISABLE||kind==MX5_DR_NATIVE_POSITION) beta_pending_entry_=BETA_GATE_WAITING;
    beta_core_result_=mx5_dr_control(&beta_core_,kind,x,beta_position_seq_);
    return beta_core_result_;
}
void Pipeline::beta_step(const mx5_dr_interval& base,double rate) {
    if (!beta_enabled_||!beta_core_.seeded) return;
    // 3.4: a latched reverse while the wheels exceed 15 km/h for more than
    // 2 s contradicts the latch. Withdraw until a new accepted fix reseeds.
    if (base.reverse_active==1&&speed_.value*3.6>beta_.reverse_suspect_kmh) {
        if (!beta_reverse_fast_since_) beta_reverse_fast_since_=base.start_ns;
        if (base.end_ns>beta_reverse_fast_since_&&
            base.end_ns-beta_reverse_fast_since_>beta_.reverse_suspect_ns) {
            beta_reverse_suspect_=true; beta_reverse_fast_since_=0;
            beta_control(MX5_DR_DISABLE); return;
        }
    } else beta_reverse_fast_since_=0;
    mx5_dr_interval b=base; b.context=beta_core_.estimate.context;
    // Rule 4 zero. The wheel speed times the learned wheel scale
    // (validation/WHEEL_SCALE_2026-12-11.md): the factor changes only with a
    // new SPEED sample (the core rejects a new speed under the same producer
    // sequence) and never during a GPS outage; see the SPEED_EVENT dispatch.
    b.speed_mps=ws_on_?speed_.value*ws_applied_:speed_.value; b.yaw_rad_s=rate;
    // v1.0.7 (validation/WHEEL_HEADING_V107_2026-11-08.md): in a GPS outage
    // the front-wheel differential replaces the gyro rate, except for this
    // interval when the wheel event is stale, conflicting, reversing, a front
    // wheel is stopped or the rate is not physical.
    const bool outage=wheel_ep_.active&&beta_mode_==0;
    bool wheel=false;
    if (outage) {
        const double eps=wheel_eps_.eps();
        const double w=wheel_yaw_rate(speed_.front_diff,speed_.value,eps);
        wheel=wheel_rate_usable(status_.have_speed,speed_.time,b.end_ns,speed_.wheel_zero_conflict,
            b.reverse_active,speed_.front_low,w,beta_core_.config.physical_yaw_max_rad_s);
        // Low-speed gyro (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md):
        // in a tight turn the front difference under-reads; use the gyro rate.
        // A saturated gyro window (yaw rail, +-77 deg/s) reads no more than
        // the rail: a larger wheel rate in the same direction is the closer one.
        const bool gyro_clipped=yaw_.yaw_rail==YAW_RAIL_MOVING&&w*rate>0.0&&std::fabs(w)>std::fabs(rate);
        if (low_gyro_on_&&wheel&&!gyro_clipped&&wheel_turn_tight(w,speed_.value)) { wheel=false; ++wheel_ep_.tight_steps; }
        if (wheel) { b.yaw_rad_s=w; wheel_ep_.eps=eps; wheel_ep_.eps_learned=wheel_eps_.learned(); }
        // The rate may now change within one yaw window, which the core
        // rejects for one yaw evidence (same producer sequence). In the
        // outage every interval restates the yaw evidence with a fresh local
        // sequence (as latch_evidence does for reverse); its timing is
        // unchanged, so the yaw window age and lease checks still apply. A
        // GPS return reseeds the core, which clears its interval history.
        if (beta_core_.have_interval) b.yaw.producer_seq=beta_core_.last_interval.yaw.producer_seq+1;
    }
    if (beta_core_.have_interval)
        b.received_ns=max64(b.received_ns,beta_core_.last_interval.received_ns);
    // The sensor rate (wheel or gyro) this interval would integrate without a
    // map. Tunnel centreline steering (validation/TUNNEL_MAP_STEER_2026-11-14.md)
    // only replaces the rate the BETA core integrates; budgets and records
    // keep the sensor rate.
    const double sensor_rate=b.yaw_rad_s;
    if (tunnel_.mode!=TUNNEL_OFF) {
        if (outage) b.yaw_rad_s=tunnel_steer(b,sensor_rate);
        else tunnel_.mode=TUNNEL_OFF;
    }
    beta_core_result_=mx5_dr_step(&beta_core_,&b);
    if (outage) {
        if (wheel) ++wheel_ep_.wheel_steps; else ++wheel_ep_.gyro_steps;
        if (wheel_ep_.shadow_ok) {
            // Gyro shadow: the same interval with the shipped rate. Record only.
            mx5_dr_interval g=b; g.yaw_rad_s=rate;
            if (shadow_core_.have_interval) g.received_ns=max64(g.received_ns,shadow_core_.last_interval.received_ns);
            if (mx5_dr_step(&shadow_core_,&g)==MX5_DR_OK) wheel_ep_.gyro_heading_rad=shadow_core_.estimate.body_heading_rad;
            else wheel_ep_.shadow_ok=false;
        }
        if (beta_core_result_==MX5_DR_OK) {
            wheel_ep_.wheel_heading_rad=beta_core_.estimate.body_heading_rad; wheel_ep_.end_ns=b.end_ns;
            if (wheel_ep_.map) {
                // The record keeps the sensor-only heading; the steered
                // core and the sensor-only shadow positions at the same end.
                const mx5_dr_snapshot& e=beta_core_.estimate;
                wheel_ep_.wheel_heading_rad=tunnel_.sens_heading_rad;
                wheel_ep_.core_lat=e.latitude_deg; wheel_ep_.core_lon=e.longitude_deg;
                wheel_ep_.core_heading_rad=e.body_heading_rad;
                wheel_ep_.map_s_m=tunnel_.s_anchor+e.distance_m;
                if (wheel_ep_.sens_ok) {
                    wheel_ep_.sens_lat=sensor_core_.estimate.latitude_deg;
                    wheel_ep_.sens_lon=sensor_core_.estimate.longitude_deg;
                }
            }
        }
    }
    if (beta_core_result_!=MX5_DR_OK) { beta_core_failure_=beta_core_result_; tunnel_.mode=TUNNEL_OFF; }
    if (beta_core_result_==MX5_DR_OK) {
        const double dt=double(b.end_ns-b.start_ns)/1e9;
        beta_rotation_rad_+=std::fabs(sensor_rate)*dt;
        // 3.3: the rotation part of hb(tau) in the position budget. R at the
        // interval end bounds R(tau) inside it (R only grows).
        beta_rotation_budget_m_+=b.speed_mps*beta_.rotation_budget_per_rad*beta_rotation_rad_*dt;
    }
}
// G3 record-only observation (see G3Motion). Reads drained events only;
// writes nothing but g3_.
void Pipeline::g3_speed(const Event& e) {
    if (!beta_enabled_||!finite(e.value)||e.value<0||!finite(e.wheel_max)) return;
    // Start-up movement check (G3_BOOT_* in pipeline.h): until the first
    // moving wheel event, record whether motion may have been missed.
    if (!g3_.first_move_ns) {
        if (!g3_.last_speed_ns) { if (e.wheel_max>0.0) g3_.boot_motion|=G3_BOOT_FIRST_MOVING; }
        else if (e.time>g3_.last_speed_ns) {
            const uint64_t gap=e.time-g3_.last_speed_ns;
            if (gap>g3_.boot_gap_ns) g3_.boot_gap_ns=gap;
            if (e.wheel_max>0.0&&gap>G3_WHEEL_GAP_NS) g3_.boot_motion|=G3_BOOT_GAP_INTO_MOTION;
            if (gap>G3_BOOT_GAP_MAX_NS) g3_.boot_motion|=G3_BOOT_LONG_GAP;
        }
    }
    if (g3_.last_speed_ns && e.time>g3_.last_speed_ns+G3_WHEEL_GAP_NS &&
        (e.wheel_max>0 || g3_.last_moving_ns==g3_.last_speed_ns)) ++g3_.wheel_gaps;
    // Exact-zero stop run: restarts after any gap above G3_WHEEL_GAP_NS (a
    // single zero sample after a gap does not continue a stop).
    if (e.wheel_max==0.0) {
        if (!g3_.zero_since_ns||!g3_.last_speed_ns||e.time<g3_.last_speed_ns||
            e.time-g3_.last_speed_ns>G3_WHEEL_GAP_NS) g3_.zero_since_ns=e.time;
    } else g3_.zero_since_ns=0;
    if (g3_.last_speed_ns&&e.time>g3_.last_speed_ns&&finite(g3_.speed_mps)) {
        const uint64_t gap=min64(e.time-g3_.last_speed_ns,G3_SPEED_GAP_MAX_NS);
        g3_.distance_m+=g3_.speed_mps*double(gap)/1e9;
    }
    if (e.time>=g3_.last_speed_ns) { g3_.last_speed_ns=e.time; g3_.speed_mps=e.value; }
    if (e.wheel_max>0.0) {
        if (e.time>g3_.last_moving_ns) g3_.last_moving_ns=e.time;
        if (!g3_.first_move_ns) {
            g3_.first_move_ns=e.time;
            g3_.first_move_reverse=reverse_latch_&&latch_valid_?latch_value_:-1;
        }
    }
}
void Pipeline::g3_yaw(const Event& e,double rate) {
    const bool moving=status_.have_speed&&finite(speed_.wheel_max)&&speed_.wheel_max>0.0;
    // Rotation that is not integrated while moving breaks the yaw chain.
    if (moving&&(!finite(rate)||e.window_end<=e.time||e.window_end-e.time>G3_YAW_WINDOW_MAX_NS||
        (g3_.yaw_end_ns&&e.time>g3_.yaw_end_ns&&e.time-g3_.yaw_end_ns>G3_YAW_HOLE_NS))) ++g3_.breaks;
    if (e.window_end>g3_.yaw_end_ns) g3_.yaw_end_ns=e.window_end;
    if (!finite(rate)||e.window_end<=e.time||!moving) return;
    const double dt=double(min64(e.window_end-e.time,G3_YAW_WINDOW_MAX_NS))/1e9;
    g3_.turn_rad+=rate*dt; g3_.abs_turn_rad+=std::fabs(rate)*dt; g3_.moving_s+=dt;
    if (e.yaw_rail==YAW_RAIL_MOVING)
        g3_.rail_excess_rad+=runtime::BETA_YAW_RAIL_EXCESS_DEG_S*PI/180*dt;
}
// MODEL rate of a drained yaw window (rad/s) for a yaw zero. A yaw rail hold
// (an init marker with all four wheels exactly zero) rotates nothing.
double Pipeline::event_rate(const Event& e,double zero) const {
    return e.yaw_rail==YAW_RAIL_HOLD?0.0:(e.mean_counts-zero)*profile_.yaw_rad_per_count;
}
bool Pipeline::beta_pair_continues(const adapter::Observation& o) const {
    if (!beta_have_prev_) return false;
    const adapter::Observation& q=beta_prev_;
    if (o.mono_ns<=q.mono_ns||o.mono_ns-q.mono_ns>beta_.fix_pair_max_ns||
        o.position.utc_seconds<=q.position.utc_seconds||
        o.position.utc_seconds-q.position.utc_seconds>beta_.utc_step_max_s) return false;
    const double utc_step=double(o.position.utc_seconds-q.position.utc_seconds);
    const double mono_step=double(o.mono_ns-q.mono_ns)/1e9;
    return std::fabs(utc_step-mono_step)<=beta_.utc_mono_tolerance_s;
}
void Pipeline::beta_record(const adapter::Observation& o,BetaAnchorGate gate,double ratio,
                          double weight,const char* source) {
    BetaAnchorRecord& r=beta_records_[beta_record_seq_%BETA_RECORD_CAPACITY];
    r.seq=++beta_record_seq_; r.mono_ns=o.mono_ns; r.utc_s=o.position.utc_seconds;
    r.mode=o.position.mode; r.gate=gate; r.hdop=o.position.horizontal;
    r.kmh=o.position.velocity_kmh; r.displacement_ratio=ratio;
    r.continuous=beta_.continuous_anchor;
    r.heading_deg=r.heading_error_rad=r.course_weight=std::numeric_limits<double>::quiet_NaN();
    r.heading_source="none";
    r.wheel_kmh=r.measured_course_deg=std::numeric_limits<double>::quiet_NaN();
    r.entry_age_s=r.entry_budget_m=std::numeric_limits<double>::quiet_NaN();
    r.entry_eps=std::numeric_limits<double>::quiet_NaN(); r.entry_eps_blocks=0;
    r.entry_reason=0;
    r.reverse_assumed=reverse_assumed();
    if(gate==BETA_GATE_ACCEPTED) {
        r.wheel_kmh=speed_.value*3.6;
        r.heading_deg=beta_core_.anchor.body_heading_rad*180/PI;
        r.heading_error_rad=beta_core_.anchor.heading_error_rad;
        r.course_weight=beta_.continuous_anchor?weight:1;
        r.heading_source=!beta_.continuous_anchor?"legacy":source;
    }
    r.streak_s=beta_streak_&&o.mono_ns>=beta_streak_mono_?double(o.mono_ns-beta_streak_mono_)/1e9:
        std::numeric_limits<double>::quiet_NaN();
}
bool Pipeline::beta_anchor_record(uint64_t seq,BetaAnchorRecord* out) const {
    if (!out||!seq||seq>beta_record_seq_||beta_record_seq_-seq>=BETA_RECORD_CAPACITY) return false;
    const BetaAnchorRecord& r=beta_records_[(seq-1)%BETA_RECORD_CAPACITY];
    if (r.seq!=seq) return false;
    *out=r; return true;
}
void Pipeline::exclude_reverse(LatchClear why) {
    // G3 (observation only): a motion input gap may hide a REVERSE change.
    if (why==LATCH_CLEAR_INPUT_GAP) ++g3_.reverse_unsure;
    if (reverse_latch_) { drop_latch(why); assumption_lost(); }
}
void Pipeline::exclude_reverse_event(const RawEvent& r) {
    // G3 (observation only): an excluded forward value hides no reverse.
    if (r.reverse!=profile_.reverse_forward_value) ++g3_.reverse_unsure;
    exclude_reverse();
}
// Rule F (v3): a seed made under the assumption whose reverse state became
// unknown again without a real forward confirmation (an excluded or rejected
// REVERSE message, whose value may be 1, or a raw epoch change) is discarded
// at once; a confirmed seed (seed_from_assumption_ false) is never touched.
// Resets do not come here: reset_beta() drops the seed anyway.
void Pipeline::assumption_lost() {
    if (seed_from_assumption_) discard_assumed_seed(status_.last_received_ns,"assumption_lost");
}
// G3 taint rule (v4): while seed_from_assumption_ is set, every BETA heading
// (and so any G3 reference adopted or carried from it) derives from an
// unconfirmed assumption. Its origin ends here and only here: confirmed by a
// real forward message (nothing happens), or unconfirmed (discard, BETA
// reset/fault, cadence fence, a new non-assumed course seed): the G3 yaw chain
// breaks (the reference is dropped) and G3Motion::discards is counted, so G3
// drops a pending request, cancels an in-flight write before its rename and
// rewrites a stored record whose heading was built before it. Independent
// of the order in which the clearing path runs (e.g. fault() resets BETA
// before a rejected REVERSE message is noticed).
void Pipeline::end_assumed_origin(bool confirmed) {
    if (seed_from_assumption_&&!confirmed) { ++g3_.breaks; ++g3_.discards; }
    seed_from_assumption_=false;
}
void Pipeline::discard_assumed_seed(uint64_t at_ns,const char* cause) {
    ++contradictions_; contradiction_ns_=at_ns; contradiction_cause_=cause;
    contradiction_seeded_=beta_enabled_&&beta_core_.seeded;
    // fence_beta() -> reset_beta() -> end_assumed_origin(false): the G3
    // chain breaks and G3Motion::discards counts it (one place for every path).
    fence_beta();
    end_assumed_origin(false);
}
void Pipeline::reset_keep_reverse(mx5_dr_context x) {
    keep_latch_on_reset_=true; reset(x); keep_latch_on_reset_=false;
}
void Pipeline::drop_latch(LatchClear why) {
    if (latch_valid_&&why<LATCH_CLEAR_COUNT) { ++latch_clears_[why]; last_latch_clear_=why; }
    if (latch_valid_) ++g3_.reverse_unsure;   // G3 observation only
    // Rule F mitigation: a latch cleared while it said reverse keeps rule F
    // off until a real message is latched again (the car may still reverse).
    if (latch_valid_) af_blocked_=latch_value_==1;
    clear_latch();
}
uint64_t Pipeline::latch_clears_total() const {
    uint64_t n=0;
    for (unsigned i=0;i<LATCH_CLEAR_COUNT;++i) n+=latch_clears_[i];
    return n;
}
const char* latch_clear_name(LatchClear why) {
    static const char* const names[]={"reset","source_epoch","rejected_reverse","excluded_reverse","input_gap"};
    return unsigned(why)<sizeof names/sizeof names[0]?names[why]:"unknown";
}
// Integrated BETA yaw (rad, fixed zero) over [begin,end]; false unless the
// closed yaw windows cover the interval without a gap.
bool Pipeline::beta_yaw_turn(uint64_t begin,uint64_t end,double* turn,double max_rate) const {
    *turn=0;
    uint64_t covered=end;
    for(size_t j=0;j<beta_yaw_size_&&covered>begin;++j) {
        const YawRecord& y=beta_yaw_[(beta_yaw_next_+HISTORY_CAPACITY-1-j)%HISTORY_CAPACITY];
        if(y.begin>=covered) continue;
        if(y.end<covered||!finite(y.rate)||(max_rate>0&&fabs(y.rate)>max_rate)) return false;
        const uint64_t from=max64(begin,y.begin);
        *turn+=y.rate*double(covered-from)/1e9; covered=from;
    }
    return covered<=begin;
}
BetaAnchorGate Pipeline::evaluate_beta_tracking(const adapter::Observation& o,
        const mx5_dr_snapshot* carried,double* heading,double* error,double* ratio,double* applied_weight,
        CourseCheck* check) const {
    const adapter::PositionInput& p=o.position;
    *ratio=std::numeric_limits<double>::quiet_NaN();
    check->chord=check->agrees=check->candidate=check->consistent=check->resync=check->reversing=false;
    check->innovation=0;
    if (!valid_gps_position(o)) return BETA_GATE_BAD_FIX;
    if (!beta_have_prev_) return BETA_GATE_PREVIOUS;
    const adapter::PositionInput& q=beta_prev_.position;
    if (p.utc_seconds==q.utc_seconds) return BETA_GATE_UTC;
    if (o.mono_ns<=beta_prev_.mono_ns||o.mono_ns-beta_prev_.mono_ns>beta_.fix_pair_max_ns||
        p.utc_seconds<q.utc_seconds||p.utc_seconds-q.utc_seconds>beta_.utc_step_max_s)
        return BETA_GATE_PREVIOUS;
    if (!beta_pair_continues(o)) return BETA_GATE_UTC_MONO;
    check->pair_begin_ns=beta_prev_.mono_ns;
    if (!finite(p.horizontal)||p.horizontal<=0||p.horizontal>beta_.anchor_hdop_max)
        return BETA_GATE_HDOP;
    const SensorRecord* wheel=causal(wheel_history_,o.mono_ns);
    if (!wheel||!finite(wheel->value)) return BETA_GATE_WHEEL;
    SensorRecord latched;
    const SensorRecord* reverse=beta_reverse_at(o.mono_ns,&latched);
    // Reversing (e.g. into a garage) keeps refreshing the position of a
    // carried estimate; the course is not a body heading then.
    if (!reverse||(reverse->value!=0&&!carried)) return BETA_GATE_REVERSE;
    check->reversing=reverse->value!=0;
    // Rule F: the assumption itself is the forward evidence (it exists only
    // while no real message is latched).
    if (!reverse_exit_seen_&&!reverse_assumed()) return BETA_GATE_REVERSE_UNPROVEN;
    // Absolute slack avoids turning GPS jitter / v*dt at a crawl into an
    // implicit minimum-speed gate. Reject gross jumps, not ordinary braking.
    double dlon=p.longitude_deg-q.longitude_deg;
    if (dlon>180) dlon-=360;
    if (dlon< -180) dlon+=360;
    const double north=(p.latitude_deg-q.latitude_deg)*111320;
    const double east=dlon*111320*std::cos((p.latitude_deg+q.latitude_deg)*0.5*PI/180);
    const double distance=std::sqrt(north*north+east*east);
    const double expected=(p.velocity_kmh+q.velocity_kmh)/7.2*
        double(p.utc_seconds-q.utc_seconds);
    *ratio=expected>0?distance/expected:std::numeric_limits<double>::quiet_NaN();
    if (std::fabs(distance-expected)>beta_.position_slack_m+0.5*expected)
        return BETA_GATE_DISPLACEMENT;
    const bool course=!check->reversing&&finite(p.heading_deg)&&p.heading_deg>=0&&p.heading_deg<360;
    if (course&&beta_have_heading_ref_&&wheel->value>0) {
        double chord;
        if (fix_distance(p,beta_heading_ref_.position,&chord)>=runtime::BETA_HEADING_BASELINE_M) {
            check->chord=true;
            check->chord_error=std::fabs(::remainder(p.heading_deg*PI/180-chord,2*PI));
            check->agrees=check->chord_error<=runtime::BETA_COURSE_CHORD_MAX_DEG*PI/180;
        }
    }
    // A stationary cold start has no observable body heading, and the first
    // heading needs a GPS displacement that confirms the course (a wrong
    // first course would otherwise be carried). Once seeded, stationary fixes
    // can refresh position without resetting heading/error.
    if (!carried&&(!course||p.velocity_kmh==0||wheel->value==0||!check->agrees)) return BETA_GATE_COURSE;
    const double v=p.velocity_kmh;
    const double confidence=v*v/(v*v+beta_.course_weight_kmh*beta_.course_weight_kmh);
    const double gps_error=beta_.heading_error_rad+(1-confidence)*PI/2;
    if (!carried) {
        *heading=p.heading_deg*PI/180; *error=gps_error;
        *applied_weight=1;
    } else {
        *heading=carried->body_heading_rad;
        *error=carried->heading_budget_rad+beta_.rotation_budget_per_rad*beta_rotation_rad_;
        // The GPS course lags the body in a turn (trip2/4 reference delay
        // ~1.3 s): while the yaw says turning, or cannot say, carry the yaw.
        double turn=0;
        const double pair_s=double(o.mono_ns-beta_prev_.mono_ns)/1e9;
        const bool quiet=beta_yaw_turn(beta_prev_.mono_ns,o.mono_ns,&turn)&&pair_s>0&&
            std::fabs(turn)/pair_s<=beta_.yaw_quiet_max_rad_s;
        // Review M1 (2026-10-09, candidate C's check, adopted after the
        // replay/synthetic comparison in validation/ENGAGEMENT_POLICY_M_2026-10-09.md):
        // the GPS course change since the reference fix must match the closed
        // yaw integral within BETA_COURSE_TURN_MAX_DEG + BETA_COURSE_TURN_FRACTION
        // x |turn|; an abrupt course change the yaw does not show (multipath)
        // neither blends nor counts towards a resync.
        double since_ref=0;
        const double ref_course=beta_heading_ref_.position.heading_deg*PI/180;
        const bool motion=beta_have_heading_ref_&&finite(ref_course)&&
            beta_yaw_turn(beta_heading_ref_.mono_ns,o.mono_ns,&since_ref)&&
            std::fabs(::remainder(p.heading_deg*PI/180-ref_course,2*PI)-since_ref)<=
                runtime::BETA_COURSE_TURN_MAX_DEG*PI/180+runtime::BETA_COURSE_TURN_FRACTION*std::fabs(since_ref);
        if (quiet&&course&&motion&&wheel->value>0&&(!check->chord||check->agrees)) {
            const double innovation=::remainder(p.heading_deg*PI/180-*heading,2*PI);
            // The robust weight below ignores a large disagreement, so a wrong
            // carried heading would never recover. A run of chord-confirmed
            // courses with a stable disagreement (the course turns with the
            // yaw) is evidence against the carried heading: reseed from it.
            if (check->chord&&std::fabs(innovation)>runtime::BETA_RESYNC_MIN_DEG*PI/180) {
                check->candidate=true; check->innovation=innovation;
                check->consistent=beta_resync_count_>0&&o.mono_ns>beta_resync_ns_&&
                    o.mono_ns-beta_resync_ns_<=runtime::BETA_RESYNC_GAP_NS&&
                    std::fabs(::remainder(innovation-beta_resync_innovation_,2*PI))<=
                        runtime::BETA_RESYNC_CONSISTENT_DEG*PI/180;
                if (check->consistent&&beta_resync_count_+1>=runtime::BETA_RESYNC_FIXES) {
                    check->resync=true; *heading=p.heading_deg*PI/180; *error=gps_error;
                    *applied_weight=1; return BETA_GATE_ACCEPTED;
                }
            }
            const double residual=innovation/beta_.course_innovation_rad;
            const double mismatch=std::fabs(v-wheel->value*3.6)/beta_.wheel_gps_speed_max_diff_kmh;
            const double weight=confidence/((1+residual*residual)*(1+mismatch*mismatch));
            *applied_weight=weight;
            const double correction=::fmax(-beta_.course_correction_rad,
                ::fmin(beta_.course_correction_rad,innovation));
            *heading=std::fmod(*heading+weight*correction+2*PI,2*PI);
            // Position refresh must not silently reset carried heading error.
            // Disagreement contributes even when the correction is clipped.
            *error=(1-weight)*(*error)+weight*(gps_error+std::fabs(innovation-correction));
        }
    }
    return BETA_GATE_ACCEPTED;
}
BetaAnchorGate Pipeline::evaluate_beta_gate(const adapter::Observation& o,double* ratio) const {
    const adapter::PositionInput& p=o.position;
    *ratio=std::numeric_limits<double>::quiet_NaN();
    if (!good_fix(o)) return BETA_GATE_BAD_FIX;
    if (!beta_have_prev_) return BETA_GATE_PREVIOUS;
    const adapter::PositionInput& q=beta_prev_.position;
    // 3.1: a pair needs a strictly increasing utc; the same second is not a
    // new measurement and keeps the baseline.
    if (p.utc_seconds==q.utc_seconds) return BETA_GATE_UTC;
    if (o.mono_ns<=beta_prev_.mono_ns||o.mono_ns-beta_prev_.mono_ns>beta_.fix_pair_max_ns||
        p.utc_seconds<q.utc_seconds||p.utc_seconds-q.utc_seconds>beta_.utc_step_max_s)
        return BETA_GATE_PREVIOUS;
    if (!beta_pair_continues(o)) return BETA_GATE_UTC_MONO;
    // 3.2: HDOP of this fix (position horizontal field).
    if (!finite(p.horizontal)||!(p.horizontal>0)||p.horizontal>beta_.anchor_hdop_max)
        return BETA_GATE_HDOP;
    // 3.2: 10 s of consecutive increasing fixes since the first fix or GPS
    // return, on both the receipt clock and the utc clock.
    if (!beta_streak_||o.mono_ns<beta_streak_mono_||
        o.mono_ns-beta_streak_mono_<beta_.anchor_settle_ns||p.utc_seconds<beta_streak_utc_||
        (p.utc_seconds-beta_streak_utc_)*1000000000ULL<beta_.anchor_settle_ns)
        return BETA_GATE_SETTLING;
    if (p.velocity_kmh<beta_.anchor_speed_min_kmh||p.velocity_kmh>beta_.anchor_speed_max_kmh)
        return BETA_GATE_SPEED;
    if (!finite(q.heading_deg)||q.heading_deg<0||q.heading_deg>=360||
        q.velocity_kmh<beta_.previous_speed_min_kmh) return BETA_GATE_PREVIOUS;
    double course=std::fabs(p.heading_deg-q.heading_deg);
    if (course>180) course=360-course;
    if (!(course<=beta_.course_step_max_deg)) return BETA_GATE_COURSE;
    // 3.2: the pair displacement must match the GPS speeds over the utc step.
    {
        double dlon=p.longitude_deg-q.longitude_deg;
        if (dlon>180) dlon-=360;
        if (dlon< -180) dlon+=360;
        const double north=(p.latitude_deg-q.latitude_deg)*111320;
        const double east=dlon*111320*std::cos((p.latitude_deg+q.latitude_deg)*0.5*PI/180);
        const double expected=(p.velocity_kmh+q.velocity_kmh)/2/3.6*
            double(p.utc_seconds-q.utc_seconds);
        *ratio=expected>0?std::sqrt(north*north+east*east)/expected:
            std::numeric_limits<double>::quiet_NaN();
        if (!(*ratio>=beta_.displacement_ratio_min&&*ratio<=beta_.displacement_ratio_max))
            return BETA_GATE_DISPLACEMENT;
    }
    // Contiguous closed yaw windows must cover [fix-window, fix], all quiet.
    if (!beta_yaw_size_||o.mono_ns<beta_.yaw_quiet_window_ns) return BETA_GATE_YAW;
    const uint64_t from=o.mono_ns-beta_.yaw_quiet_window_ns;
    uint64_t covered=0; bool reached=false;
    for (size_t j=0;j<beta_yaw_size_;++j) {
        const YawRecord& y=beta_yaw_[(beta_yaw_next_+HISTORY_CAPACITY-1-j)%HISTORY_CAPACITY];
        if (j==0) { if (y.end<o.mono_ns||y.begin>o.mono_ns) return BETA_GATE_YAW; }
        else if (y.end!=covered) return BETA_GATE_YAW;
        if (!finite(y.rate)||std::fabs(y.rate)>beta_.yaw_quiet_max_rad_s) return BETA_GATE_YAW;
        covered=y.begin;
        if (covered<=from) { reached=true; break; }
    }
    if (!reached) return BETA_GATE_YAW;
    const SensorRecord* wheel=causal(wheel_history_,o.mono_ns);
    if (!wheel||!finite(wheel->value)||
        std::fabs(p.velocity_kmh-wheel->value*3.6)>beta_.wheel_gps_speed_max_diff_kmh)
        return BETA_GATE_WHEEL;
    // Forward only: the GPS course is the body heading. Unknown never seeds.
    SensorRecord latched;
    const SensorRecord* reverse=reverse_at(o.mono_ns,&latched);
    if (!reverse||reverse->value!=0) return BETA_GATE_REVERSE;
    // 3.4: never trust a forward latch before this producer was seen leaving
    // reverse (a 1->0 transition, or a forward first message in this epoch).
    if (!reverse_exit_seen_) return BETA_GATE_REVERSE_UNPROVEN;
    return BETA_GATE_ACCEPTED;
}
// Review M3: the continuous policy's decision when the GPS goes (mode 0).
// FRESH: the last accepted position is at most BETA_POSITION_MAX_AGE_NS old.
// FALLBACK: older, but the seeded estimate has not failed, the last accepted
// position is at most the bounded duration (60 s) old, the honest budget is
// within the bounded accuracy (40 m) and every rejected data-valid fix since
// then agreed with the estimate. Positions are still refreshed only from
// fixes passing every check (HDOP <= 3 among them); the fallback only lets an
// outage start from the dead-reckoned estimate. Assess it once when the wheels
// first contradict a FIX. At stock loss the seed and duration must still be
// valid, but an eligible outage has already passed its entry budget check.
bool Pipeline::beta_entry(const adapter::Observation& o) {
    const runtime::BetaProfile bounded=runtime::beta_profile_bounded();
    const mx5_dr_snapshot& e=beta_core_.estimate;
    const bool have_fix=beta_fix_ns_&&o.mono_ns>=beta_fix_ns_;
    const double age=have_fix?double(o.mono_ns-beta_fix_ns_)/1e9:std::numeric_limits<double>::quiet_NaN();
    const double honest=beta_core_.seeded?e.error_budget_m+beta_rotation_budget_m_:
        std::numeric_limits<double>::quiet_NaN();
    BetaAnchorGate gate=BETA_GATE_ENTRY_REFUSED;
    const char* why="unseeded";
    if (!beta_core_.seeded) why="unseeded";
    else if (!have_fix) why="age";
    else if (o.mono_ns-beta_fix_ns_<=runtime::BETA_POSITION_MAX_AGE_NS) { gate=BETA_GATE_ENTRY_FRESH; why="fresh"; }
    else if (e.reason!=MX5_DR_OK||e.state!=MX5_DR_READY||e.frontier_ns!=o.mono_ns) why="state";
    else if (!(age<=bounded.duration_max_s)) why="age";
    else if (beta_pending_entry_==BETA_GATE_ENTRY_FRESH||beta_pending_entry_==BETA_GATE_ENTRY_FALLBACK) {
        gate=beta_pending_entry_; why=gate==BETA_GATE_ENTRY_FRESH?"fresh_at_stale":"fallback_at_stale";
    } else if (!(honest<=bounded.accuracy_max_m)) why="budget";
    else if (!beta_fix_agrees_) why="disagree";
    else { gate=BETA_GATE_ENTRY_FALLBACK; why="fallback"; }
    if (o.position.mode!=0) {
        beta_pending_entry_=gate;
        return gate!=BETA_GATE_ENTRY_REFUSED;
    }
    beta_record(o,gate,std::numeric_limits<double>::quiet_NaN());
    BetaAnchorRecord& r=beta_records_[(beta_record_seq_-1)%BETA_RECORD_CAPACITY];
    r.entry_eps=wheel_eps_.eps(); r.entry_eps_blocks=wheel_eps_.blocks();
    r.entry_age_s=age; r.entry_budget_m=honest; r.entry_reason=why;
    // An unseeded core keeps the historical GAP control (it reports NO_SEED).
    return gate!=BETA_GATE_ENTRY_REFUSED||!beta_core_.seeded;
}
// Review M2: reseed the core at its own dead-reckoned estimate when the GPS
// returns, with the carried heading and the honest position/heading budgets
// (not a GPS anchor, so beta_fix_ns_ and the rotation budget stay as they
// are). The next fix that passes the pair, displacement, HDOP and reverse
// checks refreshes only the position (the reverse-case approach); a second
// outage before then must pass beta_entry() on the unchanged evidence.
bool Pipeline::beta_carry_across_return(const adapter::Observation& o,const mx5_dr_snapshot& carried,
                                        double stop_dwell) {
    if (beta_core_result_!=MX5_DR_OK||beta_position_seq_==UINT64_MAX||!carried.derived_utc_ns) return false;
    mx5_dr_anchor a=mx5_dr_anchor(); a.context=beta_core_.estimate.context;
    a.anchor_id=a.position_seq=++beta_position_seq_; a.measured_ns=o.mono_ns;
    a.utc_ns=carried.derived_utc_ns;
    a.latitude_deg=carried.latitude_deg; a.longitude_deg=carried.longitude_deg;
    a.body_heading_rad=carried.body_heading_rad;
    a.position_error_m=carried.error_budget_m; a.heading_error_rad=carried.heading_budget_rad;
    a.quality=MX5_DR_MODEL;
    beta_core_result_=mx5_dr_seed(&beta_core_,&a);
    if (beta_core_result_!=MX5_DR_OK) { beta_core_failure_=beta_core_result_; return false; }
    beta_core_.stop_dwell_s=stop_dwell; beta_core_.estimate.stopped=carried.stopped;
    return true;
}
// Rule F (runtime::BETA_ASSUME_FORWARD_*). Called for every mode 1/2 fix
// drained by the BETA core before its gate. Only the BETA gates read the
// result (beta_reverse_at, latch_evidence(allow_assumed)); nothing else.
void Pipeline::beta_assume_forward(const adapter::Observation& o) {
    if (!beta_.assume_forward||!beta_.continuous_anchor||!reverse_latch_||latch_valid_||assumed_forward_||
        af_blocked_) {
        af_count_=0; return;
    }
    const adapter::PositionInput& p=o.position;
    // A repeated utc second is the same fix: it neither continues nor breaks the run.
    if (af_count_&&beta_have_prev_&&valid_gps_position(o)&&p.utc_seconds==beta_prev_.position.utc_seconds&&
        beta_prev_.mono_ns==af_last_ns_) return;
    const SensorRecord* wheel=causal(wheel_history_,o.mono_ns);
    const bool fix=raw_epoch_&&valid_gps_position(o)&&finite(p.heading_deg)&&p.heading_deg>=0&&p.heading_deg<360&&
        finite(p.horizontal)&&p.horizontal>0&&p.horizontal<=beta_.anchor_hdop_max&&
        p.velocity_kmh>=runtime::BETA_ASSUME_FORWARD_MIN_KMH&&
        wheel&&finite(wheel->value)&&
        std::fabs(p.velocity_kmh-wheel->value*3.6)<=beta_.wheel_gps_speed_max_diff_kmh;
    if (!fix) { af_count_=0; return; }
    double turn_error=std::numeric_limits<double>::quiet_NaN();
    bool continues=false;
    if (af_count_&&beta_have_prev_&&beta_prev_.mono_ns==af_last_ns_&&beta_pair_continues(o)) {
        const adapter::PositionInput& q=beta_prev_.position;
        double chord;
        const double distance=fix_distance(p,q,&chord);
        const double expected=(p.velocity_kmh+q.velocity_kmh)/7.2*double(p.utc_seconds-q.utc_seconds);
        double turn=0;
        if (std::fabs(distance-expected)<=beta_.position_slack_m+0.5*expected&&
            distance>=runtime::BETA_HEADING_BASELINE_M&&
            std::fabs(::remainder(p.heading_deg*PI/180-chord,2*PI))<=runtime::BETA_COURSE_CHORD_MAX_DEG*PI/180&&
            beta_yaw_turn(beta_prev_.mono_ns,o.mono_ns,&turn)) {
            const double error=std::fabs(::remainder((p.heading_deg-q.heading_deg)*PI/180,2*PI)-turn);
            turn_error=error*180/PI;
            continues=error<=runtime::BETA_COURSE_TURN_MAX_DEG*PI/180+runtime::BETA_COURSE_TURN_FRACTION*std::fabs(turn);
        }
    }
    af_count_=continues?af_count_+1:1;
    ReverseAssumptionFix f={o.mono_ns,p.velocity_kmh,wheel->value*3.6,continues?turn_error:
        std::numeric_limits<double>::quiet_NaN()};
    if (af_count_>runtime::BETA_ASSUME_FORWARD_FIXES) af_count_=runtime::BETA_ASSUME_FORWARD_FIXES;
    if (af_count_==1) af_run_[0]=f;
    else if (af_count_<=3) af_run_[af_count_-1]=f;
    af_last_ns_=o.mono_ns;
    if (af_count_<runtime::BETA_ASSUME_FORWARD_FIXES) return;
    assumed_forward_=true; assumed_time_=o.mono_ns; assumed_epoch_=raw_epoch_; ++assumptions_;
    assumption_.mono_ns=o.mono_ns; assumption_.epoch=raw_epoch_;
    for (unsigned k=0;k<3;++k) assumption_.fixes[k]=af_run_[k];
    af_count_=0;
}
// ---- Tunnel centreline steering (validation/TUNNEL_MAP_STEER_2026-11-14.md)
// Lock once per outage, at the GPS-loss transition: the last accepted fix
// (the BETA core's anchor) must match exactly one chain with the evaluator's
// entry gates (tunnel_map.h). No match leaves the ordinary BETA DR untouched.
void Pipeline::tunnel_lock(const adapter::Observation& o) {
    tunnel_.mode=TUNNEL_OFF;
    if (!tunnel_map_) return;
    // wheel_ep_.chk_*: what this check saw, for the tunnel_map row only.
    wheel_ep_.chk_why=TUNNEL_WHY_NO_FIX;
    if (!beta_core_.seeded||!beta_fix_ns_) return;
    const mx5_dr_anchor& a=beta_core_.anchor;
    wheel_ep_.chk_why=TUNNEL_WHY_INPUT;
    if (!finite(a.latitude_deg)||!finite(a.longitude_deg)||!finite(a.body_heading_rad)) return;
    // Entry speed provenance: the evaluator uses the pre-loss fix speed. Use
    // the last observation's GPS speed only when it is the accepted fix that
    // seeded the core (beta_fix_ns_); otherwise the core's (wheel) speed. A
    // gate-rejected fix must not lend its speed to a different anchor.
    double speed_kmh=beta_core_.estimate.speed_mps*3.6;
    if (beta_have_prev_&&beta_prev_.mono_ns==beta_fix_ns_&&finite(beta_prev_.position.velocity_kmh))
        speed_kmh=beta_prev_.position.velocity_kmh;
    // Fix age: from the newest valid fix before the loss, accepted by the
    // BETA gate or not (the evaluator's GATE_MAX_AGE_S on its pre-loss fix);
    // the fix just before a portal is often degraded and not accepted, which
    // leaves the anchor about 2 s old. Position, course and catch-up stay the
    // anchor's.
    const double age_s=tunnel_fix_ns_&&o.mono_ns>=tunnel_fix_ns_?double(o.mono_ns-tunnel_fix_ns_)/1e9:-1.0;
    TunnelMatch m;
    TunnelMatchInfo info;
    // GPS lag shift: the map is matched where the receiver measured the fix
    // (a moved anchor can lie past the portal, or beside a curved chain), and
    // the move is added to the along-chain position below.
    const bool moved=shift_anchor_id_&&a.anchor_id==shift_anchor_id_;
    const bool matched=tunnel_map_match(tunnel_map_,moved?shift_raw_lat_:a.latitude_deg,
                                        moved?shift_raw_lon_:a.longitude_deg,a.body_heading_rad*180.0/PI,speed_kmh,
                                        age_s,&m,&info);
    wheel_ep_.chk_why=uint8_t(info.why); wheel_ep_.chk_near=info.near;
    wheel_ep_.chk_cand=uint16_t(info.candidates<65535u?info.candidates:65535u);
    wheel_ep_.chk_kmh=float(speed_kmh); wheel_ep_.chk_age_s=float(age_s);
    wheel_ep_.chk_side_m=float(info.lateral_m); wheel_ep_.chk_s_m=float(info.s_m);
    wheel_ep_.chk_dh_deg=float(info.dh_deg); wheel_ep_.chk_len_m=float(info.length_m);
    if (!matched) return;
    // The core's distance counts from the anchor (mx5_dr_seed zeroes it), so
    // s = s_anchor + distance also catches up the wheel distance travelled
    // between the anchor fix and the loss transition.
    const double d0=beta_core_.estimate.distance_m;
    const double mlat=tunnel_map_m_per_deg_lat(a.latitude_deg),mlon=tunnel_map_m_per_deg_lon(a.latitude_deg);
    if (!finite(d0)||d0<0||!(mlat>1.0)||!(mlon>1.0)) { wheel_ep_.chk_why=TUNNEL_WHY_FRAME; return; }
    // The baseline of every later s (s_anchor + distance), not only of the
    // first sample: the moved anchor lies shift_along_m_ past the match.
    tunnel_.mode=TUNNEL_MAP; tunnel_.chain=m.chain_index; tunnel_.s_anchor=m.s_m+(moved?shift_along_m_:0.0);
    tunnel_.length_m=tunnel_map_->chains[m.chain_index].length_m;
    tunnel_.m_lat=mlat; tunnel_.m_lon=mlon;
    tunnel_.sens_heading_rad=beta_core_.estimate.body_heading_rad; tunnel_.sens_turn_rad=0;
    const uint64_t t0=beta_core_.estimate.frontier_ns;
    tunnel_.next_check_ns=add(t0,uint64_t(TUNNEL_MAP_RELEASE_CHECK_S*1e9));
    tunnel_.samples[0].t=t0; tunnel_.samples[0].s=tunnel_.s_anchor+d0; tunnel_.samples[0].turn=0;
    tunnel_.nsamples=1; tunnel_.next_sample=1;
    // Sensor-only shadow (record only): the same core, never steered.
    sensor_core_=beta_core_;
    wheel_ep_.map=true; wheel_ep_.sens_ok=true; wheel_ep_.map_rel=TUNNEL_REL_NONE; wheel_ep_.map_rel_ns=0;
    wheel_ep_.map_len_m=tunnel_.length_m; wheel_ep_.map_s_m=tunnel_.s_anchor+d0; wheel_ep_.map_dev_deg=0;
    const mx5_dr_snapshot& e=beta_core_.estimate;
    wheel_ep_.core_lat=wheel_ep_.sens_lat=e.latitude_deg; wheel_ep_.core_lon=wheel_ep_.sens_lon=e.longitude_deg;
    wheel_ep_.core_heading_rad=e.body_heading_rad;
}
void Pipeline::tunnel_release(int mode,unsigned why,uint64_t at) {
    tunnel_.mode=mode;
    if (wheel_ep_.map_rel==TUNNEL_REL_NONE) { wheel_ep_.map_rel=uint8_t(why); wheel_ep_.map_rel_ns=at?at:1; }
}
// The yaw rate the BETA core integrates over interval b while locked. MAP:
// turn the core onto the chain tangent at the interval's end (the core keeps
// its own position, so the entry lateral offset stays); FREE: follow the
// parallel sensor heading; END: the sensor rate from the heading it has.
// Advances the sensor-only shadow and the 1 Hz yaw-mismatch release check.
double Pipeline::tunnel_steer(const mx5_dr_interval& b,double sensor_rate) {
    const double dt=double(b.end_ns-b.start_ns)/1e9;
    if (!tunnel_map_||tunnel_.chain>=tunnel_map_->nchains||!(dt>0)) { tunnel_.mode=TUNNEL_OFF; return sensor_rate; }
    // The parallel sensor heading: the sensor-only shadow's heading (the
    // core's own stop rules), else the plain integral of the sensor rate.
    double sens=tunnel_.sens_heading_rad+(b.speed_mps>0?sensor_rate*dt:0.0);
    if (wheel_ep_.sens_ok) {
        mx5_dr_interval v=b; v.yaw_rad_s=sensor_rate;
        if (sensor_core_.have_interval) v.received_ns=max64(v.received_ns,sensor_core_.last_interval.received_ns);
        if (mx5_dr_step(&sensor_core_,&v)==MX5_DR_OK) sens=sensor_core_.estimate.body_heading_rad;
        else wheel_ep_.sens_ok=false;
    }
    tunnel_.sens_turn_rad+=::remainder(sens-tunnel_.sens_heading_rad,2*PI);
    sens=std::fmod(sens,2*PI); if (sens<0) sens+=2*PI;
    tunnel_.sens_heading_rad=sens;
    const double d=beta_core_.estimate.distance_m+b.speed_mps*dt;
    const double s_end=tunnel_.s_anchor+(finite(d)?d:0.0);
    if (tunnel_.mode==TUNNEL_MAP) {
        // Reverse: the core distance is unsigned, the along-position would
        // run forward. Past the chain end (a fork or loop end alike): no
        // extrapolation, the sensor rate from the last tangent.
        if (b.reverse_active==1) tunnel_release(TUNNEL_FREE,TUNNEL_REL_REV,b.end_ns);
        else if (s_end>tunnel_.length_m) tunnel_release(TUNNEL_END,TUNNEL_REL_END,b.end_ns);
    }
    double rate=sensor_rate;
    // Stopped or zero speed: the sensor rate, exactly as without the map (the
    // core holds the heading and budgets this rate; the stop rules see the
    // same input).
    const bool moving=b.speed_mps>0&&!(beta_core_.estimate.stopped&&b.speed_mps<beta_core_.config.stop_exit_mps);
    if (moving&&(tunnel_.mode==TUNNEL_MAP||tunnel_.mode==TUNNEL_FREE)) {
        const double target=tunnel_.mode==TUNNEL_MAP?
            tunnel_map_tangent_deg(tunnel_map_,tunnel_.chain,s_end,tunnel_.m_lat,tunnel_.m_lon)*PI/180.0:
            tunnel_.sens_heading_rad;
        const double lim=beta_core_.config.physical_yaw_max_rad_s;
        rate=::remainder(target-beta_core_.estimate.body_heading_rad,2*PI)/dt;
        if (!finite(rate)) rate=sensor_rate;
        if (rate>lim) rate=lim;
        if (rate< -lim) rate=-lim;
    }
    // Yaw-mismatch release (tools/map_aid_eval.py run_guarded): once per
    // second, the sensor heading change since t_w = max(t - 10 s, lock) minus
    // the tangent change over the same along-distance.
    if (tunnel_.mode==TUNNEL_MAP&&b.end_ns>=tunnel_.next_check_ns) {
        // One second after this check (not after the missed due time): a
        // pause in the intervals must not make every following one a check.
        tunnel_.next_check_ns=add(b.end_ns,uint64_t(TUNNEL_MAP_RELEASE_CHECK_S*1e9));
        TunnelSample& n=tunnel_.samples[tunnel_.next_sample];
        n.t=b.end_ns; n.s=s_end; n.turn=tunnel_.sens_turn_rad;
        tunnel_.next_sample=(tunnel_.next_sample+1)%TUNNEL_SAMPLES;
        if (tunnel_.nsamples<TUNNEL_SAMPLES) ++tunnel_.nsamples;
        const uint64_t window=uint64_t(TUNNEL_MAP_RELEASE_WINDOW_S*1e9);
        const TunnelSample* w=&n;
        for (unsigned k=0;k<tunnel_.nsamples;++k) {
            const TunnelSample& c=tunnel_.samples[k];
            if (c.t+window>=b.end_ns&&c.t<w->t) w=&c;
        }
        const double tan_now=tunnel_map_tangent_deg(tunnel_map_,tunnel_.chain,s_end,tunnel_.m_lat,tunnel_.m_lon);
        const double tan_w=tunnel_map_tangent_deg(tunnel_map_,tunnel_.chain,w->s,tunnel_.m_lat,tunnel_.m_lon);
        const double dev=(tunnel_.sens_turn_rad-w->turn)*180.0/PI-tunnel_map_ang_deg(tan_now-tan_w);
        if (std::fabs(dev)>wheel_ep_.map_dev_deg) wheel_ep_.map_dev_deg=std::fabs(dev);
        if (std::fabs(dev)>TUNNEL_MAP_RELEASE_DEG) tunnel_release(TUNNEL_FREE,TUNNEL_REL_YAW,b.end_ns);
    }
    return rate;
}
// A send slot is generation-fenced at a GPS return. Navigation has the
// causal wheel history at the time of the drained POSITION itself.
adapter::SpeedCheck Pipeline::fix_speed_check(uint64_t now,double kmh) const {
    if (now<runtime::STALE_SPEED_LAG_FROM_NS) return adapter::SPEED_CHECK_NONE;
    const SpeedPublication wheel=speed_publication(now);
    if (!wheel.ok||now-wheel.measured_ns>runtime::BETA_SENSOR_SILENCE_NS)
        return adapter::SPEED_CHECK_NONE;
    const SpeedBand band=speed_band(now-runtime::STALE_SPEED_LAG_FROM_NS,now-runtime::STALE_SPEED_LAG_TO_NS);
    const double scale=wheel_calibration().active_scale;
    if (!band.ok||band.slip_mps>runtime::STALE_SPEED_SLIP_MPS||!finite(scale)||scale<=0)
        return adapter::SPEED_CHECK_NONE;
    return adapter::speed_in_wheel_band(kmh/3.6,band.lo_mps*scale,band.hi_mps*scale,wheel.speed_mps*scale)?
        adapter::SPEED_CHECK_IN_BAND:adapter::SPEED_CHECK_STALE;
}
void Pipeline::beta_position(const adapter::Observation& o) {
    if (!beta_enabled_||!beta_core_.configured) return;
    const int mode=o.position.mode;
    const bool valid=valid_gps_position(o);
    const adapter::SpeedCheck speed_check=beta_.wheel_evidence&&valid?
        fix_speed_check(o.mono_ns,o.position.velocity_kmh):adapter::SPEED_CHECK_NONE;
    const bool stale=speed_check==adapter::SPEED_CHECK_STALE;
    {
        // v1.0.7 eps learner: good fixes only (a forward GPS course).
        const adapter::PositionInput& p=o.position;
        const bool good=!stale&&valid&&finite(p.heading_deg)&&p.heading_deg>=0&&p.heading_deg<360&&
            p.velocity_kmh>=WheelEps::min_kmh()&&finite(p.horizontal)&&p.horizontal>0&&
            p.horizontal<=beta_.anchor_hdop_max&&!(reverse_latch_&&latch_valid_&&latch_value_==1);
        wheel_eps_.fix(o.mono_ns,p.utc_seconds,good,p.heading_deg);
        // Record the receiver cadence independently of the position seed.
        // tunnel_lock uses only the accepted anchor for map geometry.
        if (valid&&p.utc_seconds!=tunnel_fix_utc_) { tunnel_fix_ns_=o.mono_ns; tunnel_fix_utc_=p.utc_seconds; }
    }
    if (ws_on_) {
        // Wheel scale evidence: the fix at its measurement time. The drain
        // has already handed over every wheel, REVERSE and yaw event up to
        // this POSITION's hook time, which is later than the measurement.
        const adapter::PositionInput& p=o.position;
        WheelScaleFix f;
        const uint64_t age=adapter::gps_fix_age_ns(o.mono_ns,o.lds_association,&f.timed);
        f.timed=f.timed&&o.mono_ns>age; f.t_ns=f.timed?o.mono_ns-age:0;
        f.utc_s=p.utc_seconds; f.valid=valid; f.fix_class=o.position_class==adapter::POSITION_FIX;
        f.mode=mode; f.lat_deg=p.latitude_deg; f.lon_deg=p.longitude_deg;
        f.course_deg=adapter::gps_fix_course_deg(p.heading_deg,o.lds_association);
        f.kmh=p.velocity_kmh; f.hd=p.horizontal;
        // Ruling T1-a: the RMC status counts only when the LDS heading field
        // has an origin (the rule of runtime.cpp's heading_rmc_status).
        namespace T=sensors::nmea_course_token;
        const bool origin=o.lds_association.fields[sensors::lds_lineage::HEADING].write_sequence!=0;
        const T::RmcStatus rmc=o.lds_association.heading_rmc_status;
        f.rmc_ok=!(origin&&(rmc==T::RMC_V||rmc==T::RMC_OTHER));
        ws_.fix(f,[this](uint64_t b,uint64_t e,double* deg) {
            double rad;
            if (!beta_yaw_turn(b,e,&rad)) return false;
            *deg=rad*180/PI; return true;
        });
    }
    if (mode!=0) { wheel_ep_.active=false; tunnel_.mode=TUNNEL_OFF; }
    if (mode==0||mode==3) {
        park_wheel_reject_ns_=0;
        if (beta_mode_!=mode) {
            bool refuse=false;
            if (mode==0 && beta_.unbounded && beta_.continuous_anchor) refuse=!beta_entry(o);
            else if (mode==0 && beta_.unbounded && beta_core_.seeded) {
                // Legacy (unbounded && !continuous_anchor): replay-only
                // counterfactual (replay_beta --engagement legacy), never a
                // product profile. Tunnel mode lifted only the in-outage
                // limits, so an anchor that integrated through a long
                // GPS-present stretch must not start an episode: the bounded
                // envelope applies at the moment the GPS goes.
                const runtime::BetaProfile bounded=runtime::beta_profile_bounded();
                const mx5_dr_snapshot& e=beta_core_.estimate;
                refuse=e.elapsed_s>bounded.duration_max_s ||
                    e.error_budget_m+beta_rotation_budget_m_>bounded.accuracy_max_m;
            }
            if (refuse) {
                beta_control(MX5_DR_DISABLE);
                beta_mode_=mode; beta_have_prev_=false; beta_streak_=false;
                beta_have_heading_ref_=false; beta_resync_count_=0; return;
            }
            beta_control(mode==0?MX5_DR_GAP:MX5_DR_NATIVE_POSITION);
            if (mode==0&&beta_core_result_==MX5_DR_OK&&beta_core_.seeded) {
                // v1.0.7: the outage starts; the gyro shadow is a copy of
                // the BETA core that keeps the shipped gyro rule.
                shadow_core_=beta_core_;
                std::memset(&wheel_ep_,0,sizeof wheel_ep_);
                wheel_ep_.outage=++outages_;
                wheel_ep_.start_ns=o.mono_ns; wheel_ep_.end_ns=beta_core_.estimate.frontier_ns;
                wheel_ep_.active=true; wheel_ep_.shadow_ok=true;
                wheel_ep_.wheel_heading_rad=wheel_ep_.gyro_heading_rad=beta_core_.estimate.body_heading_rad;
                wheel_ep_.eps=wheel_eps_.eps(); wheel_ep_.eps_learned=wheel_eps_.learned();
                if (beta_.unbounded&&beta_.continuous_anchor) tunnel_lock(o);
            }
        }
        beta_mode_=mode; beta_have_prev_=false; beta_streak_=false;
        beta_have_heading_ref_=false; beta_resync_count_=0; return;
    }
    if (mode!=1&&mode!=2) {
        park_wheel_reject_ns_=0;
        beta_control(MX5_DR_DISABLE); beta_gate_=BETA_GATE_BAD_FIX;
        beta_mode_=mode; beta_have_prev_=false; beta_streak_=false;
        beta_have_heading_ref_=false; beta_resync_count_=0;
        beta_record(o,beta_gate_,std::numeric_limits<double>::quiet_NaN()); return;
    }
    const mx5_dr_snapshot carried=beta_core_.estimate;
    const double carried_stop_dwell=beta_core_.stop_dwell_s;
    const bool have_heading=beta_core_.seeded&&carried.frontier_ns==o.mono_ns&&
        carried.reason==MX5_DR_OK;
    const bool returned=beta_mode_==0;
    if (beta_mode_==0||beta_mode_==3) beta_control(MX5_DR_GPS_RETURN);
    // Back-to-back tunnels (review M2): an unseeded core needs PREVIOUS ->
    // COURSE -> seed (>= 3 fixes) before a second outage could start. Carry the
    // yaw heading and the honest budgets across the return instead; the next
    // fix that passes every check refreshes only the position.
    if (returned&&beta_.continuous_anchor&&have_heading&&carried.state==MX5_DR_ACTIVE) {
        if (beta_.wheel_evidence&&beta_.unbounded&&beta_core_result_==MX5_DR_OK) {
            // GPS_RETURN fenced publication and cleared interval history.
            // Keep propagating from the same origin until a position is
            // accepted, even if the first return has no usable UTC.
            beta_core_.seeded=1;
            beta_core_.estimate.state=MX5_DR_READY;
            beta_core_.estimate.reason=MX5_DR_OK;
            beta_core_.stop_dwell_s=carried_stop_dwell;
        } else beta_carry_across_return(o,carried,carried_stop_dwell);
    }
    beta_mode_=mode;
    // GPS lag shift: the way the car went since the receiver measured this
    // fix. Above 10 km/h the direction is the fix's own course turned by the
    // yaw since (the direction of travel whatever the gear); below, the
    // carried heading, only with a forward reverse record. The same share by
    // GPS speed as the send hook (adapter::gps_lag_ramp).
    double shift_north=0,shift_east=0; bool shifted=false;
    const ShiftNote* sent=0;
    for (unsigned k=0;k<SHIFT_NOTES&&position_shift_on_&&valid;++k)
        if (shift_notes_[k].have&&shift_notes_[k].call==o.call_sequence) sent=&shift_notes_[k];
    if (sent) {
        // What the send hook did with this fix (note_send).
        shift_north=sent->north_m; shift_east=sent->east_m; shifted=shift_north!=0||shift_east!=0;
    } else if (position_shift_on_&&valid) {
        const uint64_t age=adapter::gps_fix_age_ns(o.mono_ns,o.lds_association);
        const double ramp=adapter::gps_lag_ramp(o.position.velocity_kmh);
        double h=0; bool have=false;
        if (adapter::gps_fix_course_deg(o.position.heading_deg,o.lds_association)>=0&&
            o.position.velocity_kmh>=10.0) {
            h=o.position.heading_deg*PI/180+(o.mono_ns>age?motion_turn(o.mono_ns-age,o.mono_ns):0.0); have=true;
        } else if (have_heading) {
            SensorRecord latched;
            const SensorRecord* reverse=beta_reverse_at(o.mono_ns,&latched);
            if (reverse&&reverse->value==0) { h=carried.body_heading_rad; have=true; }
        }
        if (have&&ramp>0&&motion_since(o.mono_ns,age,h,&shift_north,&shift_east)) {
            shift_north*=ramp; shift_east*=ramp;
            shifted=finite(shift_north)&&finite(shift_east)&&std::fabs(shift_north)<=adapter::GPS_LAG_MAX_SHIFT_M&&
                std::fabs(shift_east)<=adapter::GPS_LAG_MAX_SHIFT_M;
        }
    }
    // Before a heading exists both ends of its evidence must be usable:
    // a bad-HDOP fix cannot start the pair preceding the course chord.
    const bool cold_bad_hdop=beta_.wheel_evidence&&valid&&beta_.continuous_anchor&&!have_heading&&
        !(o.position.horizontal>0&&o.position.horizontal<=beta_.anchor_hdop_max);
    if ((beta_.continuous_anchor&&stale)||cold_bad_hdop) {
        // Keep the last good pair endpoint. The existing pair time limit
        // decides whether a later usable fix can still be compared with it.
        beta_have_heading_ref_=false;
        af_count_=beta_resync_count_=0;
        if (stale&&beta_.unbounded&&beta_pending_entry_==BETA_GATE_WAITING)
            beta_entry(o);
        if (stale&&garage_reference_) park_wheel_reject_ns_=o.mono_ns;
        beta_gate_=stale?BETA_GATE_WHEEL:BETA_GATE_HDOP;
        beta_record(o,beta_gate_,std::numeric_limits<double>::quiet_NaN());
        return;
    }
    // Only a fix passing the selected policy refreshes position. A failing fix
    // leaves the previous position, heading and clock untouched; it never
    // reseeds or disables the estimate.
    // Rule F before the gate: the third qualifying fix is evaluated with the
    // assumed forward state (and becomes the first course reference).
    beta_assume_forward(o);
    double ratio,heading=o.position.heading_deg*PI/180,heading_error=beta_.heading_error_rad,weight=0;
    CourseCheck check=CourseCheck();
    beta_gate_=beta_.continuous_anchor?
        evaluate_beta_tracking(o,have_heading?&carried:0,&heading,&heading_error,&ratio,&weight,&check):
        evaluate_beta_gate(o,&ratio);
    if (beta_.continuous_anchor&&(beta_gate_==BETA_GATE_ACCEPTED||beta_gate_==BETA_GATE_COURSE)) {
        // A data-valid fix: advance the course baseline and the resync run.
        if (check.reversing) { beta_have_heading_ref_=false; beta_resync_count_=0; }
        else if (!beta_have_heading_ref_||check.chord) { beta_heading_ref_=o; beta_have_heading_ref_=true; }
        if (check.resync||!check.candidate) { if (check.chord||check.resync) beta_resync_count_=0; }
        else {
            beta_resync_count_=check.consistent?beta_resync_count_+1:1;
            beta_resync_innovation_=check.innovation; beta_resync_ns_=o.mono_ns;
        }
    }
    if (beta_.continuous_anchor) {
        // Review H1: a GPS course chord must never span a reverse manoeuvre,
        // whatever the gate (an unseeded core rejects reverse fixes as
        // REVERSE before the bookkeeping above): after a reverse then forward
        // drive the chord from a pre-reverse reference points backwards and
        // would seed a heading 180 deg wrong.
        SensorRecord latched;
        const SensorRecord* reverse=beta_reverse_at(o.mono_ns,&latched);
        if (!reverse||reverse->value!=0) { beta_have_heading_ref_=false; beta_resync_count_=0; }
        // Review M3 entry evidence: a rejected data-valid fix must agree with
        // the dead-reckoned estimate (honest budget + slack) for a later
        // fallback entry. A fix that cannot be compared counts as disagreeing.
        if (valid&&beta_gate_!=BETA_GATE_ACCEPTED&&beta_core_.seeded) {
            const mx5_dr_snapshot& e=beta_core_.estimate;
            adapter::PositionInput at=o.position;
            at.latitude_deg=e.latitude_deg; at.longitude_deg=e.longitude_deg;
            double course;
            // The estimate says where the car is now: compare the moved fix.
            adapter::PositionInput fix=o.position;
            if (shifted) {
                fix.latitude_deg+=shift_north/111320.0;
                fix.longitude_deg+=shift_east/(111320.0*std::cos(fix.latitude_deg*PI/180));
            }
            if (e.frontier_ns!=o.mono_ns||e.reason!=MX5_DR_OK||
                !(fix_distance(fix,at,&course)<=
                  e.error_budget_m+beta_rotation_budget_m_+beta_.position_slack_m))
                beta_fix_agrees_=false;
        }
    }
    // 3.1-3.2 bookkeeping: a no-fix value (utc 0) ends the run; the same utc
    // second keeps the baseline; any other valid fix becomes the baseline and
    // either continues the run or starts a new one.
    if (!valid) { beta_have_prev_=false; beta_streak_=false; }
    else if (beta_gate_!=BETA_GATE_UTC) {
        if (!beta_pair_continues(o)) {
            beta_streak_=true; beta_streak_mono_=o.mono_ns; beta_streak_utc_=o.position.utc_seconds;
        }
        beta_prev_=o; beta_have_prev_=true;
    }
    if (beta_gate_!=BETA_GATE_ACCEPTED) { beta_record(o,beta_gate_,ratio); return; }
    if (beta_position_seq_==UINT64_MAX) {
        beta_gate_=BETA_GATE_CORE; beta_record(o,beta_gate_,ratio); return;
    }
    mx5_dr_anchor a=mx5_dr_anchor(); a.context=beta_core_.estimate.context;
    a.anchor_id=a.position_seq=++beta_position_seq_; a.measured_ns=o.mono_ns;
    a.utc_ns=o.position.utc_seconds*1000000000ULL;
    a.latitude_deg=o.position.latitude_deg; a.longitude_deg=o.position.longitude_deg;
    shift_anchor_id_=0;
    if (shifted) {
        shift_raw_lat_=a.latitude_deg; shift_raw_lon_=a.longitude_deg; shift_anchor_id_=a.anchor_id;
        shift_along_m_=shift_north*std::cos(heading)+shift_east*std::sin(heading);
        if (!(shift_along_m_>0)) shift_along_m_=0;
        a.latitude_deg+=shift_north/111320.0;
        a.longitude_deg+=shift_east/(111320.0*std::cos(a.latitude_deg*PI/180));
    }
    a.body_heading_rad=heading;
    a.position_error_m=beta_.anchor_error_m; a.heading_error_rad=heading_error;
    a.quality=MX5_DR_MODEL;
    beta_core_result_=mx5_dr_seed(&beta_core_,&a);
    if (beta_core_result_==MX5_DR_OK) {
        if(beta_.continuous_anchor&&have_heading) {
            // 1 Hz stationary position refreshes must not restart the 1.5 s
            // stop confirmation forever and integrate gyro bias while parked.
            beta_core_.stop_dwell_s=carried_stop_dwell;
            beta_core_.estimate.stopped=carried.stopped;
        }
        beta_core_failure_=MX5_DR_OK;
        beta_rotation_rad_=0; beta_rotation_budget_m_=0; beta_conflict_since_=0;
        beta_reverse_suspect_=false;
        beta_fix_ns_=o.mono_ns; beta_fix_agrees_=true; beta_pending_entry_=BETA_GATE_WAITING;
        // Rule F origin (v3): a heading taken from a GPS course (seed or
        // resync) inherits the current reverse basis; a refresh keeps the
        // carried heading's origin (and an assumed refresh marks it).
        if (reverse_assumed()) seed_from_assumption_=true;
        else if (!have_heading||check.resync) end_assumed_origin(false);
        // A reverse position refresh must not restart the sustained
        // reverse-contradiction timer (3.4).
        if (!(beta_.continuous_anchor&&check.reversing)) beta_reverse_fast_since_=0;
    }
    else beta_gate_=BETA_GATE_CORE;
    beta_record(o,beta_gate_,ratio,weight,check.reversing?"reverse":!have_heading?"seed":check.resync?"resync":weight>0?"blend":"yaw");
    BetaAnchorRecord& record=beta_records_[(beta_record_seq_-1)%BETA_RECORD_CAPACITY];
    // A position refresh that only carries yaw gives the receiver course zero weight.
    if (record.course_weight>0&&speed_check==adapter::SPEED_CHECK_IN_BAND&&
        o.position.velocity_kmh>=WheelEps::min_kmh())
        record.measured_course_deg=o.position.heading_deg;
    consider_park_body(o,record,check,heading,heading_error);
}

void Pipeline::consider_park_body(const adapter::Observation& o,const BetaAnchorRecord& record,
                                 const CourseCheck& check,double heading,double heading_error) {
    if (!finite(record.measured_course_deg) ||
        park_gear_.source!=2 || park_gear_.value<1 || park_gear_.value>6 ||
        !park_gear_.generation || park_gear_.ns>o.mono_ns ||
        !g3_.last_speed_ns || g3_.last_speed_ns>o.mono_ns ||
        o.mono_ns-g3_.last_speed_ns>G3_WHEEL_GAP_NS ||
        fabs(record.kmh-record.wheel_kmh)>beta_.wheel_gps_speed_max_diff_kmh) return;

    // A speed rejection only opens a short window. The reference must come
    // from a later accepted course whose displacement and yaw support it.
    static const uint64_t recovery_ns=10000000000ULL;
    static const double recovery_min_kmh=15.0;
    static const double recovery_chord_deg=8.0;
    const double speed=fmin(record.kmh,record.wheel_kmh);
    double pair_turn,tail;
    const bool recovery=park_wheel_reject_ns_ && o.mono_ns>park_wheel_reject_ns_ &&
        o.mono_ns-park_wheel_reject_ns_<=recovery_ns && finite(record.wheel_kmh) &&
        speed>=recovery_min_kmh && check.chord &&
        check.chord_error<=recovery_chord_deg*PI/180 &&
        // Limit every closed yaw window. Opposite turns can hide in the signed mean.
        beta_yaw_turn(check.pair_begin_ns,o.mono_ns,&pair_turn,beta_.yaw_quiet_max_rad_s) &&
        g3_.yaw_end_ns>=o.mono_ns &&
        beta_yaw_turn(o.mono_ns,g3_.yaw_end_ns,&tail,beta_.yaw_quiet_max_rad_s);
    const double course=record.measured_course_deg*PI/180;
    if (recovery) {
        const double k=beta_.course_weight_kmh;
        // Match the G3 integral's frontier. Charge both the disagreement
        // with the displacement and the short unverified course-to-tail turn.
        heading=course+tail;
        const double gps_error=beta_.heading_error_rad+k*k/(speed*speed+k*k)*PI/2;
        heading_error=fmax(10*PI/180,gps_error)+check.chord_error+fabs(tail);
    } else if (!record.reverse_assumed ||
               fabs(::remainder(heading-course,2*PI))>
                   fmin(heading_error,runtime::BETA_RESYNC_MIN_DEG*PI/180)) return;
    // Choose the lower honest budget at this instant. Both references then
    // grow by the same G3 garage terms. No position or send reads this state.
    const double growth=fmax(runtime::G3_GARAGE_YAW_ERROR_RAD_S,beta_.yaw_error_rad_s)*(g3_.moving_s-park_body_.moving)+
        runtime::G3_GARAGE_ROTATION_PER_RAD*(g3_.abs_turn_rad-park_body_.abs_turn)+(g3_.rail_excess_rad-park_body_.rail);
    if (park_body_.continuous(g3_,park_gear_.generation) &&
        park_body_.uncertainty+growth<heading_error) return;
    park_body_={park_gear_,o.mono_ns,heading,heading_error,g3_.turn_rad,g3_.abs_turn_rad,
                g3_.moving_s,g3_.rail_excess_rad,g3_.breaks,g3_.reverse_discards,g3_.wheel_gaps,recovery};
}
PipelineResult Pipeline::drain(uint64_t watermark) {
    if (!configured_) return PIPELINE_BAD_INPUT;
    if (watermark<watermark_) return fault(PIPELINE_CLOCK_RESET);
    while (size_ && queue_[0].time<=watermark) {
        Event e=queue_[0];
        // The first yaw callback supplies only the opening boundary. Until
        // it arrives, even an unseeded model cannot safely commit later raw
        // or GPS times: the next callback may create an earlier mean window.
        if(model_&&!last_yaw_time_) {
            if(watermark>e.time&&
               watermark-e.time>core_.config.sample_age_max_ns)
                return fault(PIPELINE_MISSING_SENSOR);
            break;
        }
        // A mean yaw callback closes the window that began at the previous
        // callback. Keep later wheel/GPS events, including mode transitions,
        // queued until that window arrives. This boundary also applies to a
        // seeded model: a pending GPS revocation must not commit later input
        // before an earlier yaw window. Pending non-gap positions hide the
        // old output; an ACTIVE model's repeated GAP is already mode 0.
        if(model_ && last_yaw_time_ && e.time>last_yaw_time_) {
            if(!core_.seeded && sensor_timeout_due(watermark))
                return fault(PIPELINE_MISSING_SENSOR);
            break;
        }
        const uint64_t faults=status_.resets;
        PipelineResult r=advance(e.time);
        if (status_.resets!=faults) return status_.result;
        // A READY stationary observation may await its closed mean window
        // within the original sensor-age deadline. Pending GPS already hides
        // diagnostics. Other GPS/anchor revocation must drain past missing
        // coverage so a fresh sequence can establish a new anchor.
        if (r!=PIPELINE_OK) {
            bool revoke=false;
            const bool stopped_ready_wait=r==PIPELINE_WAITING&&model_&&core_.seeded&&
                core_.estimate.state==MX5_DR_READY;
            for (size_t j=0;j<size_&&queue_[j].time<=watermark;++j) {
                if(queue_[j].kind==ANCHOR_EVENT)revoke=true;
                if(queue_[j].kind==POSITION_EVENT&&queue_[j].observation.position.mode!=0) {
                    const adapter::Observation& o=queue_[j].observation;
                    if(!stopped_ready_wait||!valid_gps_position(o)||o.position.velocity_kmh>=1.8)
                        revoke=true;
                }
            }
            if (revoke) {
                // Qualified anchors/controls below already revoke explicitly.
                // An extra local DISABLE would consume their generation before
                // the captured adapter transition can be applied. No snapshot
                // escapes this single-owner drain; pending controls also suppress
                // diagnostic/publication before it runs. Keep MODEL semantics.
                if(model_)control(MX5_DR_DISABLE);
                if (status_.resets!=faults) return status_.result;
                have_fix_=false;
            }
            else {
                if (core_.seeded&&watermark>core_.estimate.frontier_ns&&
                    watermark-core_.estimate.frontier_ns>core_.config.sample_age_max_ns)
                    return fault(PIPELINE_MISSING_SENSOR);
                status_.result=r; return r;
            }
        }
        for (size_t j=1;j<size_;++j) queue_[j-1]=queue_[j];
        --size_; watermark_=e.time;
        gps_wheel_.advance(e.time);
        switch(e.kind) {
        case SPEED_EVENT:
            g3_speed(e);
            speed_=e; status_.have_speed=true;
            if(beta_enabled_)wheel_eps_.wheel(e.time,e.front_diff,e.value);
            if(ws_on_&&beta_enabled_) {
                ws_.wheel(e.time,e.value,e.front_mean,e.rear_mean,e.evidence.source_epoch);
                // The only place the factor changes: with this new SPEED
                // sample, and never during a BETA GPS outage.
                if(!(wheel_ep_.active&&beta_mode_==0))ws_applied_=ws_.k();
            }
            if(model_)remember(wheel_history_,e);
            if(beta_enabled_) {
                BandRecord& b=band_[band_next_];
                b.time=e.time;b.mean=e.value;b.front=e.front_mean;b.rear=e.rear_mean;
                band_next_=(band_next_+1)%BAND_CAPACITY;
                if(band_size_<BAND_CAPACITY)++band_size_;
            }
            gps_wheel_.wheels(e.time,e.received,e.value,e.wheel_spread); break;
        case REVERSE_EVENT:
            reverse_=e; status_.have_reverse=true;
            if(model_)remember(reverse_history_,e);
            if(reverse_latch_) {
                // 3.4: proof that this change-only producer reports leaving reverse.
                // Or the first message of this source epoch says forward.
                if(latch_valid_&&latch_value_==1&&int(e.value)==0)reverse_exit_seen_=true;
                if(!reverse_any_seen_&&int(e.value)==0)reverse_exit_seen_=true;
                reverse_any_seen_=true;
                latch_valid_=true; latch_value_=int(e.value); latch_time_=e.time;
                latch_received_=e.received; latch_epoch_=e.evidence.source_epoch;
                // Rule F: a real message always overrides (and ends) the assumption
                // and lifts the reverse-at-clear block. v3 origin tracking: a
                // real 0 confirms a seed made under the assumption; a real 1
                // while such a seed exists contradicts it (its body heading is
                // 180 deg wrong if the car was reversing), however the
                // assumption flag itself was cleared: the seed is discarded and
                // BETA re-qualifies through the normal path with the real latch.
                const bool contradicted=seed_from_assumption_&&int(e.value)==1;
                assumed_forward_=false; af_count_=0; af_last_ns_=0; af_blocked_=false;
                if(int(e.value)==0) end_assumed_origin(true);
                if(contradicted) {
                    ++g3_.reverse_discards;
                    discard_assumed_seed(e.received,"reverse_message");
                }
            }
            if(ws_on_&&beta_enabled_)ws_.reverse(e.time,int(e.value));
            gps_wheel_.reverse(e.time,e.received,int(e.value)); break;
        case YAW_EVENT:
            yaw_=e; status_.have_yaw=true;
            if(beta_enabled_) {
                YawRecord& y=beta_yaw_[beta_yaw_next_];
                y.begin=e.time; y.end=e.window_end;
                y.rate=event_rate(e,beta_.yaw_zero);
                beta_yaw_next_=(beta_yaw_next_+1)%HISTORY_CAPACITY;
                if(beta_yaw_size_<HISTORY_CAPACITY)++beta_yaw_size_;
                g3_yaw(e,y.rate);
            }
            gps_wheel_.yaw(e.time,e.window_end,e.received,
                event_rate(e,gyro_bias_.status().active_zero)); break;
        case ANCHOR_EVENT:
            if (core_.estimate.state==MX5_DR_ACTIVE||core_.estimate.state==MX5_DR_NATIVE||
                e.anchor.context.generation>context().generation) {
                mx5_dr_result cr=mx5_dr_control(&core_,MX5_DR_GPS_RETURN,e.anchor.context,
                    e.anchor.position_seq?e.anchor.position_seq-1:0);
                if (cr!=MX5_DR_OK) {
                    status_.core_result=cr;
                    if(!model_&&owns_qualified_revoker())return reject_core(PIPELINE_CORE_REJECTED);
                    control(MX5_DR_DISABLE);
                    if (status_.resets!=faults) return status_.result;
                    status_.core_result=cr;
                    status_.result=PIPELINE_CORE_REJECTED; return status_.result;
                }
                position_seq_=e.anchor.position_seq-1;
            }
            status_.core_result=mx5_dr_seed(&core_,&e.anchor);
            position_seq_=max64(position_seq_,e.anchor.position_seq);
            if (status_.core_result!=MX5_DR_OK) {
                return reject_core(PIPELINE_CORE_REJECTED);
            }
            // A directly owned qualified Pipeline may recover through a new
            // verified anchor after a fault. It owns the new candidate again,
            // so its next fault/destructor must revoke that generation.
            if(!model_&&qualified_retired_) {
                qualified_retired_=false;retired_from_generation_=0;
            }
            if(!model_&&owns_qualified_revoker()) {
                qualified_anchor_call_sequence_=e.anchor_call_sequence;
                qualified_anchor_paired_=false;
            }
            break;
        case POSITION_EVENT:
            // BETA first: MODEL controls below clear the causal wheel history.
            beta_position(e.observation);
            r=apply_position(e.observation);
            if (status_.resets!=faults) return status_.result;
            if(!model_&&owns_qualified_revoker()&&r!=PIPELINE_OK)return r;
            break;
        }
    }
    uint64_t through=watermark;
    if (status_.have_yaw) through=min64(through,yaw_.window_end);
    PipelineResult r=advance(through);
    // An unseeded MODEL has no core frontier. Silence after a closed yaw
    // window still needs a bounded source-fault reason even with an empty
    // queue; otherwise warmup can appear healthy indefinitely.
    if (model_ && !core_.seeded && sensor_timeout_due(watermark))
        return fault(PIPELINE_MISSING_SENSOR);
    if (core_.seeded && sensor_timeout_due(watermark))
        return fault(PIPELINE_MISSING_SENSOR);
    // A future mean window may begin at the current frontier. Do not commit
    // unused wall time as a measurement watermark.
    if (core_.seeded) watermark_=max64(watermark_,core_.estimate.frontier_ns);
    status_.result=r; return r;
}
Diagnostic Pipeline::diagnostic(uint64_t now) const {
    Diagnostic d=Diagnostic(); d.status=status_;
    d.result=model_?mx5_dr_get_model_snapshot(&core_,now,context(),&d.snapshot):
                    mx5_dr_get_snapshot(&core_,now,context(),&d.snapshot);
    for (size_t i=0;i<size_;++i) {
        if (((queue_[i].kind==POSITION_EVENT&&queue_[i].observation.position.mode!=0)||
             queue_[i].kind==ANCHOR_EVENT)&&queue_[i].time<=now) {
            d.snapshot.valid=0; d.snapshot.model_valid=0;
            d.result=MX5_DR_E_NO_SEED; break;
        }
    }
    return d;
}
bool Pipeline::pending_position(uint64_t mono_ns) const {
    for(size_t i=0;i<size_;++i)
        if(queue_[i].kind==POSITION_EVENT&&queue_[i].time==mono_ns)return true;
    return false;
}
bool Pipeline::sensor_timeout_due(uint64_t watermark_ns) const {
    if(!configured_)return false;
    const uint64_t last=core_.seeded?core_.estimate.frontier_ns:
        (model_?last_yaw_time_:0);
    return last&&watermark_ns>last&&
        watermark_ns-last>core_.config.sample_age_max_ns;
}
bool Pipeline::yaw_source_timeout_due(uint64_t observed_ns) const {
    return configured_&&model_&&last_yaw_time_&&observed_ns>last_yaw_time_&&
        observed_ns-last_yaw_time_>core_.config.sample_age_max_ns;
}
runtime::CoreBridgeResult Pipeline::qualified_snapshot(uint64_t now,
        const runtime::CoreBridgeQualification& q,adapter::DrSnapshot* out) const {
    // Never expose the core sensor lease as an adapter-ready snapshot. The
    // caller may publish this result directly, so it is valid only now.
    return qualified_publication(now,q,now,out);
}
runtime::CoreBridgeResult Pipeline::qualified_publication(uint64_t now,
        const runtime::CoreBridgeQualification& q,uint64_t requested_until,
        adapter::DrSnapshot* out) const {
    if (!out) return runtime::CORE_BRIDGE_NO_OUTPUT;
    *out=adapter::DrSnapshot();
    if (model_||!owns_qualified_revoker()||!qualified_anchor_paired_||
        q.now_mono_ns!=now||diagnostic(now).result!=MX5_DR_OK)
        return runtime::CORE_BRIDGE_UNQUALIFIED;
    for (size_t i=0;i<size_;++i) {
        if ((queue_[i].kind==POSITION_EVENT&&queue_[i].observation.position.mode!=0)||
             queue_[i].kind==ANCHOR_EVENT) {
            // diagnostic already rejected events due now. Do not let a lease
            // cross a known future revocation while the event awaits drain.
            requested_until=min64(requested_until,queue_[i].time-1);
        }
    }
    return runtime::prepare_core_publication(core_,q,requested_until,out);
}
runtime::BetaModelInput Pipeline::model_publication(uint64_t now) const {
    runtime::BetaModelInput in;
    std::memset(&in,0,sizeof in);
    in.now_mono_ns=now; in.lease_cap_mono_ns=UINT64_MAX; in.result=MX5_DR_E_CONFIG;
    if (!configured_||!model_||!beta_enabled_||!beta_core_.configured) return in;
    // Decision 4: query at the frontier (age 0). The core admits a query only
    // after the last interval's receipt, so use that earliest admissible time;
    // the core then adds (v+sv)*age to the budget itself.
    uint64_t query=beta_core_.estimate.frontier_ns;
    if (beta_core_.have_interval) query=max64(query,beta_core_.last_interval.received_ns);
    in.query_mono_ns=query;
    in.result=mx5_dr_get_model_snapshot(&beta_core_,query,beta_core_.estimate.context,&in.snapshot);
    if (in.result==MX5_DR_OK&&now<query) in.result=MX5_DR_E_TIME;
    for (size_t i=0;i<size_;++i) {
        if ((queue_[i].kind==POSITION_EVENT&&queue_[i].observation.position.mode!=0)||
             queue_[i].kind==ANCHOR_EVENT) {
            // A due GPS decision hides the output (as diagnostic() does); a
            // queued one caps the lease before it can apply.
            if (queue_[i].time<=now||queue_[i].time<=query) { in.result=MX5_DR_E_NO_SEED; break; }
            in.lease_cap_mono_ns=min64(in.lease_cap_mono_ns,queue_[i].time-1);
        }
    }
    if (in.result!=MX5_DR_OK) { in.snapshot.valid=0; in.snapshot.model_valid=0; }
    in.heading_budget_rad=in.snapshot.heading_budget_rad+beta_.rotation_budget_per_rad*beta_rotation_rad_;
    in.rotation_rad=beta_rotation_rad_; in.rotation_budget_m=beta_rotation_budget_m_;
    return in;
}
SpeedPublication Pipeline::speed_publication(uint64_t now) const {
    SpeedPublication out;
    std::memset(&out,0,sizeof out);
    if (!configured_||!model_||!beta_enabled_||!status_.have_speed) return out;
    const Event& e=speed_;
    if (!e.time||e.time>now||e.received>now||now-e.time>beta_.lease_ns) return out;
    if (!finite(e.value)||e.value<0||!finite(e.wheel_max)||e.wheel_zero_conflict) return out;
    out.stopped=e.wheel_max<=0.05;
    out.speed_mps=out.stopped?0.0:e.value;
    out.measured_ns=e.time; out.received_ns=e.received; out.ok=true;
    return out;
}
double Pipeline::motion_turn(uint64_t from,uint64_t now) const {
    if (!beta_yaw_size_||from>=now) return 0;
    const YawRecord& y=beta_yaw_[(beta_yaw_next_+HISTORY_CAPACITY-1)%HISTORY_CAPACITY];
    const uint64_t end=y.end<now?y.end:now;
    double rest=0,turn=0;
    if (end<now) {
        if (now-end>500000000ULL||!finite(y.rate)) return 0;
        rest=y.rate*double(now-max64(from,end))/1e9;
    }
    if (from<end&&!beta_yaw_turn(from,end,&turn)) return 0;
    return turn+rest;
}
int Pipeline::motion_table(uint64_t now,float* along_m,float* cross_m,float* turn_rad,int slots) const {
    along_m[0]=cross_m[0]=turn_rad[0]=0;
    if (!band_size_||slots<1) return 0;
    double scale=wheel_calibration().active_scale;
    if (!finite(scale)||scale<=0) scale=1;
    // motion_turn(from,now) for times that only go back from now: the sum over
    // the yaw history is kept between the calls (one pass over that history
    // for the whole table instead of one per piece; the same terms in the
    // same order, so the same value).
    bool broken=!beta_yaw_size_; uint64_t yaw_end=0,covered=0; double newest_rate=0,full=0; size_t yj=0;
    if (!broken) {
        const YawRecord& y=beta_yaw_[(beta_yaw_next_+HISTORY_CAPACITY-1)%HISTORY_CAPACITY];
        yaw_end=y.end<now?y.end:now; newest_rate=y.rate; covered=yaw_end;
        if (yaw_end<now&&(now-yaw_end>500000000ULL||!finite(y.rate))) broken=true;
    }
    auto turn_since=[&](uint64_t from)->double {
        if (broken||from>=now) return 0.0;
        const double rest=yaw_end<now?newest_rate*double(now-max64(from,yaw_end))/1e9:0.0;
        if (from>=yaw_end) return rest;
        while (covered>from) {
            if (yj>=beta_yaw_size_) { broken=true; return 0.0; }
            const YawRecord& y=beta_yaw_[(beta_yaw_next_+HISTORY_CAPACITY-1-yj)%HISTORY_CAPACITY];
            if (y.begin>=covered) { ++yj; continue; }
            if (y.end<covered||!finite(y.rate)) { broken=true; return 0.0; }
            if (y.begin<=from) return full+y.rate*double(covered-from)/1e9+rest;
            full+=y.rate*double(covered-y.begin)/1e9; covered=y.begin; ++yj;
        }
        return full+rest;
    };
    // One pass back through the wheel ring, cut at the slot edges.
    double ax=0,ay=0; uint64_t later=now; int k=1;
    for (size_t j=0;j<band_size_&&k<=slots;++j) {
        const BandRecord& b=band_[(band_next_+BAND_CAPACITY-1-j)%BAND_CAPACITY];
        if (b.time>=later) continue;
        if (later-b.time>500000000ULL||!finite(b.mean)||b.mean<0) break;
        while (k<=slots) {
            if (now<uint64_t(k)*adapter::MOTION_STEP_NS) return k-1;
            const uint64_t edge=now-uint64_t(k)*adapter::MOTION_STEP_NS,seg=max64(b.time,edge);
            const double t=turn_since(seg+(later-seg)/2);
            const double d=b.mean*scale*double(later-seg)/1e9;
            ax+=d*std::cos(t); ay-=d*std::sin(t);
            later=seg;
            if (seg!=edge) break;
            along_m[k]=float(ax); cross_m[k]=float(ay); turn_rad[k]=float(turn_since(edge)); ++k;
            if (b.time>=edge) break;
        }
    }
    return k-1;
}
void Pipeline::note_send(const adapter::Observation& o) {
    if (!position_shift_on_||o.kind!=adapter::Observation::SEND||o.type!=1||!o.has_payload) return;
    ShiftNote& n=shift_notes_[shift_note_next_++%SHIFT_NOTES];
    n.have=true; n.call=o.call_sequence; n.north_m=n.east_m=0;
    if (o.shift_source!=adapter::SHIFT_TABLE&&o.shift_source!=adapter::SHIFT_GPS_SPEED&&
        o.shift_source!=adapter::SHIFT_HELD) return;
    // adapter.cpp shift_put(), backwards.
    int32_t e7[4];
    for (int k=0;k<4;++k) {
        const uint8_t* b=(k<2?o.original:o.outgoing)+8+4*(k%2);
        e7[k]=int32_t(uint32_t(b[0])|(uint32_t(b[1])<<8)|(uint32_t(b[2])<<16)|(uint32_t(b[3])<<24));
    }
    n.north_m=(double(e7[2])-e7[0])/1e7*111320.0;
    n.east_m=(double(e7[3])-e7[1])/1e7*111320.0*std::cos(e7[2]/1e7*PI/180);
}
bool Pipeline::motion_since(uint64_t now,uint64_t age,double heading,double* north,double* east) const {
    *north=*east=0;
    if (!band_size_||!age||age>adapter::GPS_LAG_SPEED_AGE_MAX_NS||now<age) return false;
    const uint64_t from=now-age;
    double scale=wheel_calibration().active_scale;
    if (!finite(scale)||scale<=0) scale=1;
    uint64_t later=now;
    for (size_t j=0;j<band_size_;++j) {
        const BandRecord& b=band_[(band_next_+BAND_CAPACITY-1-j)%BAND_CAPACITY];
        if (b.time>=later) continue;
        if (later-b.time>500000000ULL||!finite(b.mean)||b.mean<0) return false;
        const uint64_t seg=max64(b.time,from);
        const double h=heading-motion_turn(seg+(later-seg)/2,now),d=b.mean*scale*double(later-seg)/1e9;
        *north+=d*std::cos(h); *east+=d*std::sin(h);
        later=seg;
        if (b.time<=from) return true;
    }
    return false;
}
SpeedBand Pipeline::speed_band(uint64_t from,uint64_t to) const {
    SpeedBand out;
    std::memset(&out,0,sizeof out);
    if (!configured_||!model_||!beta_enabled_||!band_size_||from>to) return out;
    // Newest first; events are drained in time order.
    uint64_t later=0,newest=0,earliest=0;
    bool gap=false,reached=false;
    for (size_t j=0;j<band_size_;++j) {
        const BandRecord& b=band_[(band_next_+BAND_CAPACITY-1-j)%BAND_CAPACITY];
        if (!j) newest=b.time;
        // A hole between two events that touches the window.
        if (j&&later>=from&&later-b.time>SPEED_BAND_MAX_GAP_NS) gap=true;
        later=b.time;
        if (b.time<from) { reached=true; break; }
        if (!finite(b.mean)||!finite(b.front)||!finite(b.rear)) return out;
        const double slip=std::fabs(b.rear-b.front);
        if (slip>out.slip_mps) out.slip_mps=slip;
        earliest=b.time;
        if (b.time>to) continue;
        if (!out.events||b.mean<out.lo_mps) out.lo_mps=b.mean;
        if (!out.events||b.mean>out.hi_mps) out.hi_mps=b.mean;
        ++out.events;
    }
    // The events must reach back to from and forward to to.
    if (!reached&&(!earliest||earliest-from>SPEED_BAND_MAX_GAP_NS)) gap=true;
    if (newest<to&&to-newest>SPEED_BAND_MAX_GAP_NS) gap=true;
    out.ok=!gap&&out.events>=SPEED_BAND_MIN_EVENTS;
    return out;
}
const char* beta_anchor_gate_name(BetaAnchorGate gate) {
    static const char* const names[]={"DISABLED","WAITING","ACCEPTED","BAD_FIX","SPEED",
        "PREVIOUS","COURSE","YAW","WHEEL","REVERSE","CORE","UTC","UTC_MONO","HDOP","SETTLING",
        "DISPLACEMENT","REVERSE_UNPROVEN","ENTRY_FRESH","ENTRY_FALLBACK","ENTRY_REFUSED"};
    return unsigned(gate)<sizeof names/sizeof names[0]?names[gate]:"UNKNOWN";
}
unsigned beta_heading_source_code(const char* source) {
    static const char* const names[]={"seed","blend","yaw","reverse","resync"};
    if (!source) return 0;
    for (unsigned i=0;i<sizeof names/sizeof names[0];++i)
        if (std::strcmp(source,names[i])==0) return i+1;
    return std::strcmp(source,"legacy")==0?9:0;
}
const char* pipeline_result_name(PipelineResult r) {
    static const char* const names[]={"OK","WAITING","BAD_INPUT","LATE","CLOCK_RESET",
        "SOURCE_RESET","OVERFLOW","MISSING_SENSOR","CORE_REJECTED","NO_ANCHOR",
        "STALE_INPUT"};
    return unsigned(r)<sizeof names/sizeof names[0]?names[r]:"UNKNOWN";
}
} }
