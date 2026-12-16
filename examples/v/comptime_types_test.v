const width = 16 * 2

type Word = $comptime(word(width))
type Half = $comptime(choose_word[u16](false))
type Large = $comptime(choose_word[u16](true))

struct Packet {
	data $comptime(word(width * 2))
}

struct Message {
	packet $comptime(packet_type())
}

fn widen(x $comptime(word(width))) $comptime(word(width * 2)) {
	return u64(x)
}

@[comptime]
fn word(bits int) type {
	wide := bits > 32
	if !wide && bits > 0 {
		return u32
	}
	return u64
}

@[comptime]
fn choose_word[T](wide bool) type {
	return if wide { word(64) } else { T }
}

@[comptime]
fn packet_type() type {
	return Packet
}

fn test_computed_types() {
	assert sizeof(Word) == 4
	assert sizeof(Half) == 2
	assert sizeof(Large) == 8
	message := Message{packet: Packet{data: widen(u32(42))}}
	assert message.packet.data == 42
	assert typeof(message.packet.data).name == 'u64'
}
