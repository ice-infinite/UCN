//! Product entry preflight; only permits Bootstrap, never native data.
use crate::BootstrapConfig;
use ucn_adapter::AdapterOwner;
use ucn_identity::{
    AUTHORITY_RECORD_BYTES, AUTHORITY_SCHEMA_ID, BINDING_SCHEMA_ID, IdentityOwner,
    decode_authority_record,
};
use ucn_persistence::{DomainKey, DomainKind, DomainState, Lifecycle, PersistenceOwner};
use ucn_security::SESSION_SCHEMA_ID;
use ucn_types::{Error, Result};

/// Local role selected by product configuration, not by an incoming frame.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ProductBootRole {
    /// A client can authenticate a fresh authority after Cookie exchange.
    Device,
    /// A listener requires its own recovered authority record.
    Authority,
}

/// Exact required Foundation domains, selected by the provisioned product manifest.
#[derive(Clone, Copy)]
pub struct ProductBootDomains {
    /// Authority epoch, which may be empty only while enrolling as a Device.
    pub authority: DomainKey,
    /// Device binding.
    pub binding: DomainKey,
    /// Session/high-water record.
    pub session: DomainKey,
}

impl ProductBootDomains {
    /// Validate the current recovered media before enabling Bootstrap ingress/TX.
    /// Unlike authenticated JOIN, this has no authority to publish a Session.
    ///
    /// # Errors
    /// Returns `State` for unrecovered or busy media, `Config` for a mismatched
    /// manifest, and `Access` for an unprovisioned Authority role.
    pub fn check<const D: usize, const B: usize, const S: usize>(
        self,
        owner: &PersistenceOwner<'_, D, B, S>,
        role: ProductBootRole,
    ) -> Result<()> {
        if self.authority.kind != DomainKind::IdentityBinding
            || self.binding.kind != DomainKind::IdentityBinding
            || self.authority == self.binding
            || self.session.kind != DomainKind::SecurityHighWater
            || self.authority.id == 0
            || self.binding.id == 0
            || self.session.id == 0
        {
            return Err(Error::Config);
        }
        if owner.lifecycle() != Lifecycle::Ready {
            return Err(Error::State);
        }
        for (key, schema) in [
            (self.authority, AUTHORITY_SCHEMA_ID),
            (self.binding, BINDING_SCHEMA_ID),
            (self.session, SESSION_SCHEMA_ID),
        ] {
            let view = owner.domain_get(key).map_err(|e| {
                if e == Error::NotFound {
                    Error::Config
                } else {
                    e
                }
            })?;
            if !view.required || view.schema_id != schema || view.schema_version != 1 {
                return Err(Error::Config);
            }
            if view.state != DomainState::Ready || view.pending {
                return Err(Error::State);
            }
            if key == self.authority
                && role == ProductBootRole::Authority
                && (view.record_generation == 0 || view.foundation_transaction_id == 0)
            {
                return Err(Error::Access);
            }
        }
        Ok(())
    }

    /// Open only the Bootstrap transport for an unbound Device. There is no
    /// active identity, route, or business grant in this result.
    ///
    /// # Errors
    /// Unrecovered media, wrong manifest, or an Adapter that has no valid
    /// configured Bootstrap Link or is not cold/idle.
    pub fn arm_device<
        const D: usize,
        const B: usize,
        const S: usize,
        const L: usize,
        const T: usize,
        const R: usize,
        const F: usize,
    >(
        self,
        owner: &PersistenceOwner<'_, D, B, S>,
        adapter: &mut AdapterOwner<'_, L, T, R, F>,
        config: BootstrapConfig<'_>,
        now_us: u64,
    ) -> Result<()> {
        self.check(owner, ProductBootRole::Device)?;
        config.validate(adapter, now_us)?;
        arm_ingress(adapter)
    }

    /// Arm the Authority listener only when its currently live verified epoch
    /// is exactly the record recovered from the Authority domain.
    ///
    /// # Errors
    /// Missing, expired, or different authority, bad media, or busy ingress.
    pub fn arm_authority<
        const D: usize,
        const B: usize,
        const S: usize,
        const I: usize,
        const L: usize,
        const T: usize,
        const R: usize,
        const F: usize,
    >(
        self,
        owner: &PersistenceOwner<'_, D, B, S>,
        adapter: &mut AdapterOwner<'_, L, T, R, F>,
        config: BootstrapConfig<'_>,
        identity: &IdentityOwner<'_, I>,
        now_us: u64,
        record: &mut [u8; AUTHORITY_RECORD_BYTES],
    ) -> Result<()> {
        self.check(owner, ProductBootRole::Authority)?;
        config.validate(adapter, now_us)?;
        identity.validate_authority_storage(owner, self.authority)?;
        let active = identity.authority_get(now_us)?;
        if config.realm != active.realm
            || owner.copy_body(self.authority, record)? != AUTHORITY_RECORD_BYTES
            || decode_authority_record(record)? != active
        {
            return Err(Error::Security);
        }
        arm_ingress(adapter)
    }
}

fn arm_ingress<const L: usize, const T: usize, const R: usize, const F: usize>(
    adapter: &mut AdapterOwner<'_, L, T, R, F>,
) -> Result<()> {
    if !adapter.rx_is_quiescent() || !adapter.tx_is_quiescent() {
        return Err(Error::State);
    }
    adapter.try_set_rx_enabled(true)
}
