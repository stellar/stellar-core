//! IPC message types for communication between Core and Overlay.
//!
//! These types mirror the C++ definitions in src/overlay/IPC.h exactly.
//! Message format: [type:u32][length:u32][payload]

use std::io::{self, Read, Write};

/// IPC message types matching Core's IPCMessageType enum.
///
/// Value ranges:
/// - 1-99: Core → Overlay messages  
/// - 100-199: Overlay → Core messages
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum MessageType {
    // ═══ Core → Overlay (Critical Path) ═══
    /// Broadcast this SCP envelope to all peers
    BroadcastScp = 1,

    /// Request top N transactions from mempool for nomination
    /// Payload: [count:4]
    GetTopTxs = 2,

    /// Request current SCP state (peer asked via GET_SCP_STATE)
    RequestScpState = 3,

    // ═══ Core → Overlay (Non-Critical) ═══
    /// Ledger closed, here's the new state
    LedgerClosed = 4,

    /// We externalized this hash, drop related data
    TxSetExternalized = 5,

    /// Response: here's the SCP state you requested
    ScpStateResponse = 6,

    /// Shutdown the overlay process
    Shutdown = 7,

    /// Configure peer addresses to connect to
    /// Payload: JSON { "known_peers": [...], "preferred_peers": [...], "listen_port": u16 }
    SetPeerConfig = 8,

    /// Submit a transaction for flooding
    /// Payload: [fee:i64][numOps:u32][txEnvelope XDR...]
    SubmitTx = 10,

    /// Request a TX set by hash
    /// Payload: [hash:32]
    RequestTxSet = 11,

    /// Cache a locally-built TX set so Rust can serve it to peers
    /// Payload: [hash:32][txSetXDR...]
    CacheTxSet = 12,

    /// Request overlay metrics snapshot (empty payload)
    RequestOverlayMetrics = 13,

    /// Push a cached TX set to every connected peer now, without waiting for
    /// their requests. Core sends it for the set it is about to propose as a
    /// round leader, after the `CacheTxSet` that carried the set.
    /// Payload: [hash:32][slotSeq:4]
    PushTxSet = 14,

    /// This node's validator identity, in answer to `OverlayIdentity`: the
    /// node key's signature over
    /// `SHA256(networkID || "stellar-overlay-peer-id" || peerId)`.
    /// Payload: [networkID:32][nodeID:32][signature:64]
    SetNodeIdentity = 15,

    /// The validators that get this node's transactions now.
    /// Payload: [everyone:1][count:4][nodeID:32]...
    /// `everyone` = 1: flood to all peers (the list is ignored).
    SetTxTargets = 16,

    /// The spanning trees the leader's tx set travels down in the next slots
    /// (see `flood::txset_tree`).
    /// Payload: [mode:1][fanout:1][slots:1]
    ///          ([slot:4 LE][seed:32][leaders:1][nodeID:32]...)...
    ///          [count:4 LE][nodeID:32]...
    /// mode: 0 off, 1 star, 2 hash, 3 rtt. fanout 0 = the smallest that
    /// reaches every node in two hops. `leaders` of a slot: the nodes that
    /// may lead it (255 = any node of the tree, no IDs follow).
    SetTxSetTree = 17,

    // ═══ Overlay → Core (Critical Path) ═══
    /// Received SCP envelope from network
    ScpReceived = 100,

    /// Response to GET_TOP_TXS request
    /// Payload: [count:4][len1:4][tx1:len1][len2:4][tx2:len2]...
    TopTxsResponse = 101,

    /// Peer requested SCP state
    PeerRequestsScpState = 102,

    // ═══ Overlay → Core (Non-Critical) ═══
    /// TX set fetched from peer (response to REQUEST_TX_SET)
    /// Payload: [hash:32][txSetXDR...]
    TxSetAvailable = 103,

    /// Overlay metrics snapshot response (JSON payload)
    OverlayMetricsResponse = 105,

    /// The overlay's libp2p peer id, sent once at startup so that Core can
    /// sign the identity binding (`SetNodeIdentity`).
    /// Payload: [peerId bytes]
    OverlayIdentity = 106,
}

impl TryFrom<u32> for MessageType {
    type Error = InvalidMessageType;

    fn try_from(value: u32) -> Result<Self, Self::Error> {
        match value {
            1 => Ok(MessageType::BroadcastScp),
            2 => Ok(MessageType::GetTopTxs),
            3 => Ok(MessageType::RequestScpState),
            4 => Ok(MessageType::LedgerClosed),
            5 => Ok(MessageType::TxSetExternalized),
            6 => Ok(MessageType::ScpStateResponse),
            7 => Ok(MessageType::Shutdown),
            8 => Ok(MessageType::SetPeerConfig),
            10 => Ok(MessageType::SubmitTx),
            11 => Ok(MessageType::RequestTxSet),
            12 => Ok(MessageType::CacheTxSet),
            13 => Ok(MessageType::RequestOverlayMetrics),
            14 => Ok(MessageType::PushTxSet),
            15 => Ok(MessageType::SetNodeIdentity),
            16 => Ok(MessageType::SetTxTargets),
            17 => Ok(MessageType::SetTxSetTree),
            100 => Ok(MessageType::ScpReceived),
            101 => Ok(MessageType::TopTxsResponse),
            102 => Ok(MessageType::PeerRequestsScpState),
            103 => Ok(MessageType::TxSetAvailable),
            105 => Ok(MessageType::OverlayMetricsResponse),
            106 => Ok(MessageType::OverlayIdentity),
            _ => Err(InvalidMessageType(value)),
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct InvalidMessageType(pub u32);

impl std::fmt::Display for InvalidMessageType {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "invalid IPC message type: {}", self.0)
    }
}

impl std::error::Error for InvalidMessageType {}

/// A single IPC message.
#[derive(Debug, Clone)]
pub struct Message {
    pub msg_type: MessageType,
    pub payload: Vec<u8>,
}

impl Message {
    pub fn new(msg_type: MessageType, payload: Vec<u8>) -> Self {
        Self { msg_type, payload }
    }
}

/// Largest payload either side accepts in one message (64 MiB); a larger
/// length is treated as a corrupt stream and ends the connection. Must equal
/// `ipc::MAX_PAYLOAD_BYTES` in Core's src/overlay/IPC.h. A mempool pull (up to
/// 2x the tx-set capacity plus a pending set's transactions, e.g. 22,700 SAC
/// payments of ~750 bytes) must fit; `CoreSender` never sends a larger payload
/// and truncates top-transaction responses to this size.
pub(crate) const MAX_PAYLOAD_SIZE: usize = 64 * 1024 * 1024;

/// Header size: 4 bytes type + 4 bytes length
const HEADER_SIZE: usize = 8;

/// Synchronous message reader/writer for Unix sockets.
///
/// Note: We use blocking I/O wrapped in tokio::task::spawn_blocking
/// because Unix domain sockets with Tokio can be tricky on some platforms.
pub struct MessageCodec;

impl MessageCodec {
    /// Read a message from a stream (blocking).
    pub fn read<R: Read>(reader: &mut R) -> io::Result<Message> {
        // Read header
        let mut header = [0u8; HEADER_SIZE];
        reader.read_exact(&mut header)?;

        let msg_type_raw = u32::from_ne_bytes(header[0..4].try_into().unwrap());
        let payload_len = u32::from_ne_bytes(header[4..8].try_into().unwrap()) as usize;

        // Sanity check
        if payload_len > MAX_PAYLOAD_SIZE {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("payload too large: {} bytes", payload_len),
            ));
        }

        // Parse message type
        let msg_type = MessageType::try_from(msg_type_raw)
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e))?;

        // Read payload
        let mut payload = vec![0u8; payload_len];
        if payload_len > 0 {
            reader.read_exact(&mut payload)?;
        }

        Ok(Message { msg_type, payload })
    }

    /// Write a message to a stream (blocking).
    pub fn write<W: Write>(writer: &mut W, msg: &Message) -> io::Result<()> {
        // Build header
        let mut header = [0u8; HEADER_SIZE];
        header[0..4].copy_from_slice(&(msg.msg_type as u32).to_ne_bytes());
        header[4..8].copy_from_slice(&(msg.payload.len() as u32).to_ne_bytes());

        // Write header + payload
        writer.write_all(&header)?;
        if !msg.payload.is_empty() {
            writer.write_all(&msg.payload)?;
        }

        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn test_roundtrip() {
        let msg = Message::new(MessageType::BroadcastScp, vec![1, 2, 3, 4]);

        let mut buf = Vec::new();
        MessageCodec::write(&mut buf, &msg).unwrap();

        let mut cursor = Cursor::new(buf);
        let decoded = MessageCodec::read(&mut cursor).unwrap();

        assert_eq!(decoded.msg_type, MessageType::BroadcastScp);
        assert_eq!(decoded.payload, vec![1, 2, 3, 4]);
    }

    // ═══ Error Handling Tests ═══

    #[test]
    fn test_invalid_message_type() {
        // Create a message with invalid type (255)
        let mut buf = Vec::new();
        buf.extend_from_slice(&255u32.to_ne_bytes()); // invalid type
        buf.extend_from_slice(&0u32.to_ne_bytes()); // zero length

        let mut cursor = Cursor::new(buf);
        let result = MessageCodec::read(&mut cursor);

        assert!(result.is_err());
        let err = result.unwrap_err();
        assert_eq!(err.kind(), std::io::ErrorKind::InvalidData);
    }

    #[test]
    fn test_payload_too_large() {
        // Create a message with payload size > MAX_PAYLOAD_SIZE
        let mut buf = Vec::new();
        buf.extend_from_slice(&1u32.to_ne_bytes()); // BroadcastScp
        buf.extend_from_slice(&((MAX_PAYLOAD_SIZE + 1) as u32).to_ne_bytes()); // over the limit

        let mut cursor = Cursor::new(buf);
        let result = MessageCodec::read(&mut cursor);

        assert!(result.is_err());
        let err = result.unwrap_err();
        assert_eq!(err.kind(), std::io::ErrorKind::InvalidData);
    }

    #[test]
    fn test_truncated_header() {
        // Only 4 bytes instead of 8
        let buf = vec![1, 0, 0, 0];
        let mut cursor = Cursor::new(buf);
        let result = MessageCodec::read(&mut cursor);

        assert!(result.is_err());
        assert_eq!(
            result.unwrap_err().kind(),
            std::io::ErrorKind::UnexpectedEof
        );
    }

    #[test]
    fn test_truncated_payload() {
        // Header says 10 bytes, but only 5 provided
        let mut buf = Vec::new();
        buf.extend_from_slice(&1u32.to_ne_bytes()); // BroadcastScp
        buf.extend_from_slice(&10u32.to_ne_bytes()); // claims 10 bytes
        buf.extend_from_slice(&[1, 2, 3, 4, 5]); // only 5 bytes

        let mut cursor = Cursor::new(buf);
        let result = MessageCodec::read(&mut cursor);

        assert!(result.is_err());
        assert_eq!(
            result.unwrap_err().kind(),
            std::io::ErrorKind::UnexpectedEof
        );
    }

    // ═══ All Message Types Roundtrip ═══

    #[test]
    fn test_all_message_types_roundtrip() {
        let test_payload = vec![0xDE, 0xAD, 0xBE, 0xEF];

        let types = [
            MessageType::BroadcastScp,
            MessageType::GetTopTxs,
            MessageType::RequestScpState,
            MessageType::LedgerClosed,
            MessageType::TxSetExternalized,
            MessageType::ScpStateResponse,
            MessageType::Shutdown,
            MessageType::SetPeerConfig,
            MessageType::SubmitTx,
            MessageType::RequestTxSet,
            MessageType::CacheTxSet,
            MessageType::RequestOverlayMetrics,
            MessageType::PushTxSet,
            MessageType::SetNodeIdentity,
            MessageType::SetTxTargets,
            MessageType::SetTxSetTree,
            MessageType::OverlayIdentity,
            MessageType::ScpReceived,
            MessageType::TopTxsResponse,
            MessageType::PeerRequestsScpState,
            MessageType::TxSetAvailable,
            MessageType::OverlayMetricsResponse,
        ];

        for msg_type in types {
            let msg = Message::new(msg_type, test_payload.clone());

            let mut buf = Vec::new();
            MessageCodec::write(&mut buf, &msg).unwrap();

            let mut cursor = Cursor::new(buf);
            let decoded = MessageCodec::read(&mut cursor).unwrap();

            assert_eq!(decoded.msg_type, msg_type, "Failed for {:?}", msg_type);
            assert_eq!(decoded.payload, test_payload);
        }
    }

    // ═══ Boundary Tests ═══

    #[test]
    fn test_max_valid_payload() {
        // Test with a payload just under the limit (1MB for practicality)
        let payload = vec![0u8; 1024 * 1024];
        let msg = Message::new(MessageType::TxSetAvailable, payload.clone());

        let mut buf = Vec::new();
        MessageCodec::write(&mut buf, &msg).unwrap();

        let mut cursor = Cursor::new(buf);
        let decoded = MessageCodec::read(&mut cursor).unwrap();

        assert_eq!(decoded.payload.len(), 1024 * 1024);
    }

    #[test]
    fn test_message_type_try_from_all_valid() {
        assert_eq!(MessageType::try_from(1).unwrap(), MessageType::BroadcastScp);
        assert_eq!(MessageType::try_from(2).unwrap(), MessageType::GetTopTxs);
        assert_eq!(
            MessageType::try_from(3).unwrap(),
            MessageType::RequestScpState
        );
        assert_eq!(MessageType::try_from(4).unwrap(), MessageType::LedgerClosed);
        assert_eq!(
            MessageType::try_from(5).unwrap(),
            MessageType::TxSetExternalized
        );
        assert_eq!(
            MessageType::try_from(6).unwrap(),
            MessageType::ScpStateResponse
        );
        assert_eq!(MessageType::try_from(7).unwrap(), MessageType::Shutdown);
        assert_eq!(
            MessageType::try_from(8).unwrap(),
            MessageType::SetPeerConfig
        );
        assert_eq!(MessageType::try_from(10).unwrap(), MessageType::SubmitTx);
        assert_eq!(
            MessageType::try_from(11).unwrap(),
            MessageType::RequestTxSet
        );
        assert_eq!(MessageType::try_from(12).unwrap(), MessageType::CacheTxSet);
        assert_eq!(
            MessageType::try_from(13).unwrap(),
            MessageType::RequestOverlayMetrics
        );
        assert_eq!(MessageType::try_from(14).unwrap(), MessageType::PushTxSet);
        assert_eq!(
            MessageType::try_from(15).unwrap(),
            MessageType::SetNodeIdentity
        );
        assert_eq!(
            MessageType::try_from(16).unwrap(),
            MessageType::SetTxTargets
        );
        assert_eq!(
            MessageType::try_from(17).unwrap(),
            MessageType::SetTxSetTree
        );
        assert_eq!(
            MessageType::try_from(106).unwrap(),
            MessageType::OverlayIdentity
        );
        assert_eq!(
            MessageType::try_from(100).unwrap(),
            MessageType::ScpReceived
        );
        assert_eq!(
            MessageType::try_from(101).unwrap(),
            MessageType::TopTxsResponse
        );
        assert_eq!(
            MessageType::try_from(102).unwrap(),
            MessageType::PeerRequestsScpState
        );
        assert_eq!(
            MessageType::try_from(103).unwrap(),
            MessageType::TxSetAvailable
        );
        assert_eq!(
            MessageType::try_from(105).unwrap(),
            MessageType::OverlayMetricsResponse
        );
    }

    #[test]
    fn test_message_type_try_from_invalid() {
        assert!(MessageType::try_from(0).is_err());
        assert!(MessageType::try_from(9).is_err()); // gap between 8 and 10
        assert!(MessageType::try_from(99).is_err());
        assert!(MessageType::try_from(104).is_err());
        assert!(MessageType::try_from(18).is_err());
        assert!(MessageType::try_from(107).is_err());
        assert!(MessageType::try_from(u32::MAX).is_err());
    }
}
