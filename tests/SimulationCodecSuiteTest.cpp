//////////////////////////////////////////////////////////////////////
//
//  SimulationCodecSuiteTest.cpp
//  Consolidated simulation cache codec tests (field, grid, mesh, points, transform, VDB import).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include <string>
#include "../src/Library/Simulation/SimulationGrid.h"
#include <algorithm>
#include <limits>
#include "../src/Library/Simulation/SimulationCache.h"
#include "TestTempDir.h"
#include <fstream>
#include <iterator>
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include <cmath>
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../tools/SimulationVDBImport.h"

// ============================================================================
//  Sub-suite: SimulationFieldTest (from SimulationFieldTest.cpp)
// ============================================================================
namespace Suite_SimulationFieldTest {
// field.v1 codec (fields on a discrete element set, for coupling ports):
// independent golden bytes, round trip, canonicality, refusals, budgets.


using namespace RISE::Simulation;

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures = 0;
constexpr std::size_t Budget = 16*1024*1024;

void Check(bool condition, const char* message, const std::string& detail = {})
{
	if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s %s\n", message, detail.c_str()); }
}

std::uint32_t Bits(float f) { std::uint32_t b; std::memcpy(&b, &f, 4); return b; }

Bytes Hex(const char* hex)
{
	auto digit = [](char c) { return c >= 'a' ? c-'a'+10 : c-'0'; };
	Bytes result;
	for (const char* p = hex; *p; p += 2) result.push_back(static_cast<std::uint8_t>(16*digit(p[0])+digit(p[1])));
	return result;
}

// Independent fixture from the wire table (Python struct): three elements of
// the mesh.v1 golden triangle's topology, "pressure" [Pa] x1, "traction" [Pa] x3.
Bytes Golden()
{
	return Hex(
		"5249534546454c44010000009c6eb9ab5cc157f4fa4f21539d5fe086be26ef18"
		"24c92bc40d303e5c90b502540300000002000800707265737375726502005061"
		"010000803f000000400000404008007472616374696f6e020050610300000000"
		"000000000000803f000000000000000000000040000000000000000000004040");
}

FieldFrame Fixture()
{
	FieldFrame f;
	f.domain = MeshTopologyDigest(3, {0, 1, 2});
	f.count = 3;
	f.channels.push_back({"pressure", "Pa", 1, {Bits(1), Bits(2), Bits(3)}});
	f.channels.push_back({"traction", "Pa", 3, {Bits(0), Bits(0), Bits(1), Bits(0), Bits(0), Bits(2), Bits(0), Bits(0), Bits(3)}});
	return f;
}

bool Same(const FieldFrame& a, const FieldFrame& b)
{
	if (a.domain != b.domain || a.count != b.count || a.channels.size() != b.channels.size()) return false;
	for (std::size_t i = 0; i < a.channels.size(); ++i)
		if (a.channels[i].name != b.channels[i].name || a.channels[i].units != b.channels[i].units ||
			a.channels[i].components != b.channels[i].components || a.channels[i].values != b.channels[i].values) return false;
	return true;
}

void GoldenAndRoundTrip()
{
	std::string error;
	Bytes encoded;
	Check(EncodeField(Fixture(), Budget, encoded, error) && encoded == Golden(), "encoder matches independent golden bytes", error);
	FieldFrame decoded;
	Check(DecodeField(Golden(), Budget, decoded, error) && Same(decoded, Fixture()), "golden decodes to the fixture", error);
	Bytes again;
	Check(EncodeField(decoded, Budget, again, error) && again == Golden(), "round trip is canonical", error);
	std::string domain;
	std::uint32_t count = 0;
	Check(PeekFieldDomain(Golden(), domain, count, error) && domain == Fixture().domain && count == 3,
		"domain and count readable from the header", error);
	FieldFrame empty = Fixture();
	empty.count = 0;
	for (auto& c : empty.channels) c.values.clear();
	Check(EncodeField(empty, Budget, encoded, error) && DecodeField(encoded, Budget, decoded, error) && decoded.count == 0,
		"an empty index space is valid", error);
}

void Refusals()
{
	std::string error;
	Bytes out{1, 2, 3};
	const Bytes keep = out;
	auto refuse = [&](FieldFrame f, const char* what) { Check(!EncodeField(f, Budget, out, error) && out == keep, what); };
	auto f = Fixture(); f.domain = "xyz"; refuse(f, "invalid domain refused");
	f = Fixture(); f.domain[0] = 'A'; refuse(f, "upper-case domain refused");
	f = Fixture(); f.channels.clear(); refuse(f, "no channels refused");
	f = Fixture(); std::swap(f.channels[0], f.channels[1]); refuse(f, "unsorted channels refused");
	f = Fixture(); f.channels[1].name = "pressure"; refuse(f, "duplicate channel refused");
	f = Fixture(); f.channels[0].values.pop_back(); refuse(f, "sample count mismatch refused");
	f = Fixture(); f.channels[0].values[0] = 0x7fc00000u; refuse(f, "NaN refused");
	f = Fixture(); f.channels[0].components = 0; refuse(f, "zero components refused");
	f = Fixture(); f.channels[0].units.clear(); refuse(f, "empty units refused");
	f = Fixture(); f.channels[0].units = "A\xcc\x8a"; refuse(f, "non-NFC units refused");
	Check(!EncodeField(Fixture(), 64, out, error) && out == keep, "encode budget refusal leaves output untouched");
	FieldFrame previous = Fixture(), decoded = previous;
	const auto golden = Golden();
	for (std::size_t n = 0; n < golden.size(); ++n) {
		Bytes cut(golden.begin(), golden.begin()+static_cast<std::ptrdiff_t>(n));
		if (DecodeField(cut, Budget, decoded, error)) { Check(false, "truncated payload refused"); break; }
	}
	Check(Same(decoded, previous), "truncation leaves output untouched");
	auto g = golden; g.push_back(0);
	Check(!DecodeField(g, Budget, decoded, error), "trailing byte refused");
	g = golden; g[8] = 2;
	Check(!DecodeField(g, Budget, decoded, error), "unknown version refused");
	g = golden; g[44] = 0xff; g[45] = 0xff; g[46] = 0xff; g[47] = 0x7f;
	Check(!DecodeField(g, Budget, decoded, error), "hostile element count refused before allocating");
	Check(!DecodeField(golden, golden.size(), decoded, error) && Same(decoded, previous), "decode budget charges input and output");
}
} // namespace

int Run()
{
	GoldenAndRoundTrip();
	Refusals();
	if (failures) { std::fprintf(stderr, "%d field codec check(s) failed\n", failures); return 1; }
	std::printf("Simulation field codec checks passed\n");
	return 0;
}

} // namespace Suite_SimulationFieldTest

// ============================================================================
//  Sub-suite: SimulationGridTest (from SimulationGridTest.cpp)
// ============================================================================
namespace Suite_SimulationGridTest {


using namespace RISE::Simulation;

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures=0;
constexpr std::size_t Budget=16*1024*1024;

void Check(bool condition,const char* message)
{
	if (!condition) { ++failures; std::fprintf(stderr,"FAIL: %s\n",message); }
}

Bytes Golden()
{
	// Independent fixture, assembled from the wire table using Python struct.
	// Channel A (dimensionless), cells [-2,2) x [3,5) x [0,1).
	const char* hex=
		"5249534547524944010000000100000001004101003101feffffff0300000000"
		"0000000400000002000000010000000000000000000040000000000000f03f00"
		"0000000000000000000000000024400000000000000000000000000000084000"
		"0000000000000000000000000010c00000000000000000000000000000000000"
		"0000000000d03f0000000000001c400000000000000000000000000000000000"
		"00000000000000000000000000f03f0000008002000000feffffff0300000000"
		"00000002000000020000000100000001000000803f0000000003000000000000"
		"00020000000200000001000000000900000080000000000000004000004040";
	auto digit=[](char c){ return c>='a' ? c-'a'+10 : c-'0'; };
	Bytes result;
	for (const char* p=hex; *p; p+=2) result.push_back(static_cast<std::uint8_t>(16*digit(p[0])+digit(p[1])));
	return result;
}

GridFrame Fixture()
{
	GridFrame frame;
	GridChannel c;
	c.name="A";
	c.units="1";
	c.origin={{-2,3,0}};
	c.dimensions={{4,2,1}};
	c.indexToWorld={{2,1,0,10, 0,3,0,-4, 0,0,.25,7, 0,0,0,1}};
	c.background[0]=0x80000000u;
	GridBlock tile;
	tile.origin=c.origin;
	tile.dimensions={{2,2,1}};
	tile.constant=true;
	tile.active={0};
	tile.values={0x3f800000};
	GridBlock dense;
	dense.origin={{0,3,0}};
	dense.dimensions={{2,2,1}};
	dense.active={9};
	dense.values={0x80000000u,0,0x40000000,0x40400000};
	c.blocks={tile,dense};
	frame.channels.push_back(c);
	return frame;
}

void PositiveTests()
{
	const auto frame=Fixture();
	const auto golden=Golden();
	std::string error;
	Bytes bytes;
	Check(EncodeGrid(frame,Budget,bytes,error) && bytes==golden,"native grid canonical golden bytes");
	GridFrame read;
	if (!DecodeGrid(golden,Budget,read,error) || read.channels.size()!=1) {
		Check(false,"decode independently encoded grid");
		return;
	}
	const auto& c=read.channels[0];
	Check(c.name=="A" && c.units=="1" && c.components==1 && c.origin==frame.channels[0].origin &&
		c.dimensions==frame.channels[0].dimensions && c.background[0]==0x80000000u,
		"signed domain and negative-zero background");
	Check(c.indexToWorld==frame.channels[0].indexToWorld &&
		c.indexToWorld[0]*-2+c.indexToWorld[1]*3+c.indexToWorld[3]==9 &&
		c.indexToWorld[5]*3+c.indexToWorld[7]==5,"known index (-2,3,0) maps to (9,5,7)");
	if (c.blocks.size()!=2) { Check(false,"two independent blocks preserved"); return; }
	Check(c.blocks[0].constant && c.blocks[0].active==Bytes{0} &&
		c.blocks[0].values==frame.channels[0].blocks[0].values,"inactive nonbackground tile");
	Check(!c.blocks[1].constant && c.blocks[1].active==Bytes{9} &&
		c.blocks[1].values==frame.channels[0].blocks[1].values,"dense mask and signed-zero active sample");

	auto vectorFrame=frame;
	auto& vector=vectorFrame.channels.emplace_back();
	vector.name="V"; vector.units="m/s"; vector.components=3;
	vector.dimensions={{1000,100,24}};
	vector.background={{0x00000001,0x80000000u,0x3f800000}};
	auto& block=vector.blocks.emplace_back();
	block.constant=true;
	block.origin={{10,70,0}};
	block.dimensions={{3,30,24}};
	block.active={1};
	block.values={0x3f800000,0,0x80000000u};
	constexpr auto limit=64*1024*1024;
	Check(EncodeGrid(vectorFrame,limit,bytes,error) && bytes.size()<1024,"sparse vector tile remains compact");
	GridFrame decoded;
	Check(DecodeGrid(bytes,limit,decoded,error) && decoded.channels.size()==2 &&
		decoded.channels[1].background==vector.background &&
		decoded.channels[1].blocks.size()==1 &&
		decoded.channels[1].blocks.front().values==block.values,"sparse vec3 topology and opaque component bits");
}

void NegativeTests()
{
	std::string error;
	Bytes sentinel{3,1,4};
	const auto expected=sentinel;
	auto rejects=[&](const GridFrame& bad) {
		return !EncodeGrid(bad,Budget,sentinel,error) && !error.empty() && sentinel==expected;
	};
	auto frame=Fixture();
	auto& c=frame.channels.front();
	c.blocks[1].origin[0]=-1;
	Check(rejects(frame),"overlap rejected with encoder output unchanged");
	c.blocks[1].origin[0]=0;
	c.blocks[1].active[0]=0x80;
	Check(rejects(frame),"unused mask bits refused");
	c.blocks[1].active[0]=1;
	c.blocks[1].values.pop_back();
	Check(rejects(frame),"wrong dense value count refused");
	frame=Fixture(); frame.channels[0].origin[0]=(std::numeric_limits<std::int32_t>::max)();
	Check(rejects(frame),"overflow of last cell coordinate refused");
	frame=Fixture(); frame.channels[0].indexToWorld[0]=0;
	Check(rejects(frame),"singular affine transform refused");
	frame=Fixture(); frame.channels[0].indexToWorld={{4,1,1,0, 1,1,1,0, 5,2,2,0, 0,0,0,1}};
	Check(rejects(frame),"linearly dependent nonzero columns refused exactly");
	frame=Fixture(); frame.channels.push_back(frame.channels.front());
	Check(rejects(frame),"duplicate channel refused");
	frame=Fixture(); frame.channels[0].units="e\xcc\x81";
	Check(rejects(frame),"non-NFC text refused");

	const auto golden=Golden();
	GridFrame retained=Fixture();
	retained.channels.front().name="previous";
	auto refuses=[&](const Bytes& input,std::size_t limit) {
		return !DecodeGrid(input,limit,retained,error) && !error.empty() &&
			retained.channels.size()==1 && retained.channels[0].name=="previous";
	};
	for (std::size_t n=0;n<golden.size();++n) {
		if (!refuses(Bytes(golden.begin(),golden.begin()+n),Budget)) {
			Check(false,"every truncated wire prefix rejected transactionally");
			break;
		}
	}
	Bytes corrupt=golden;
	corrupt.push_back(0);
	Check(refuses(corrupt,Budget),"trailing byte rejected");
	corrupt=golden; corrupt[8]=2;
	Check(refuses(corrupt,Budget),"unknown format version rejected");
	corrupt=golden;
	std::fill(corrupt.begin()+12,corrupt.begin()+16,0xff);
	Check(refuses(corrupt,Budget),"unbounded channel count refused before allocation");
	corrupt=golden;
	// Origin of second block starts at byte 213 in the fixed golden.
	std::fill(corrupt.begin()+213,corrupt.begin()+217,0xff);
	Check(refuses(corrupt,Budget),"encoded intersecting block refused");
	Check(refuses(golden,golden.size()),"aggregate decode budget enforced");
	corrupt=golden;
	std::fill(corrupt.begin()+35,corrupt.begin()+39,0x7f);
	Check(refuses(corrupt,Budget),"sparse logical expansion refused before allocation");
}

void TextBudgetTest()
{
	GridFrame frame;
	for (char suffix='A';suffix<='Z';++suffix) {
		auto& channel=frame.channels.emplace_back();
		channel.name=std::string(31,'N')+suffix;
		channel.units=std::string(32,'u');
		channel.dimensions={{1,1,1}};
	}
	Bytes bytes;
	std::string error;
	GridFrame decoded;
	if (!EncodeGrid(frame,Budget,bytes,error) || !DecodeGrid(bytes,Budget,decoded,error)) {
		Check(false,"32-byte descriptor strings encode and decode");
		return;
	}
	auto retained=bytes.capacity()+decoded.channels.capacity()*sizeof(GridChannel);
	for (const auto& channel:decoded.channels)
		retained+=channel.name.capacity()+1+channel.units.capacity()+1;
	const auto logical=5*decoded.channels.size(); // one binary32 and one mask byte per channel
	GridFrame destination;
	Check(!DecodeGrid(bytes,retained+logical-1,destination,error) && destination.channels.empty(),
		"decoder accounts for all retained string capacities and logical cells");
}
}

int Run()
{
	PositiveTests();
	NegativeTests();
	TextBudgetTest();
	if (failures==0) std::puts("SimulationGridTest passed");
	return failures ? 1 : 0;
}

} // namespace Suite_SimulationGridTest

// ============================================================================
//  Sub-suite: SimulationMeshTest (from SimulationMeshTest.cpp)
// ============================================================================
namespace Suite_SimulationMeshTest {
// mesh.v1 and mesh.v2 codecs: golden bytes (independent fixtures), round
// trip, canonicality, malformed-input refusal, budgets, topology digest, the
// static topology record and its resolution, and the cache's static payloads
// (round trip, verification failure, budget, undeclared references, a v1
// manifest kept byte-compatible without them).


using namespace RISE::Simulation;

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures=0;
constexpr std::size_t Budget=16*1024*1024;

void Check(bool condition,const char* message,const std::string& detail={})
{
	if (!condition) { ++failures; std::fprintf(stderr,"FAIL: %s %s\n",message,detail.c_str()); }
}

std::uint32_t Bits(float f) { std::uint32_t b; std::memcpy(&b,&f,4); return b; }

Bytes Hex(const char* hex)
{
	auto digit=[](char c){ return c>='a' ? c-'a'+10 : c-'0'; };
	Bytes result;
	for (const char* p=hex; *p; p+=2) result.push_back(static_cast<std::uint8_t>(16*digit(p[0])+digit(p[1])));
	return result;
}

// Independent fixture assembled from the wire table with Python struct and
// hashlib: one triangle, velocities, no normals.
Bytes Golden()
{
	return Hex(
		"524953454d455348010000000100000001006d03006d2f739c6eb9ab5cc157f4"
		"fa4f21539d5fe086be26ef1824c92bc40d303e5c90b502540300000001000000"
		"0000000001000000020000000000000000000000000000000000803f00000000"
		"000000000000000000000040000000bf00000000000000000000803f00000000"
		"000000000000803f0000000000000000000080bf");
}

MeshFrame Fixture()
{
	MeshFrame m;
	m.positionUnits="m";
	m.velocityUnits="m/s";
	m.positions={Bits(0),Bits(0),Bits(0), Bits(1),Bits(0),Bits(0), Bits(0),Bits(2),Bits(-.5f)};
	m.velocities={Bits(0),Bits(0),Bits(1), Bits(0),Bits(0),Bits(1), Bits(0),Bits(0),Bits(-1)};
	m.indices={0,1,2};
	return m;
}

bool Same(const MeshFrame& a,const MeshFrame& b)
{
	return a.positionUnits==b.positionUnits && a.velocityUnits==b.velocityUnits && a.positions==b.positions &&
		a.velocities==b.velocities && a.normals==b.normals && a.indices==b.indices;
}

MeshFrame Sheet(std::uint32_t n,float lift)
{
	MeshFrame m;
	for (std::uint32_t j=0;j<n;++j) for (std::uint32_t i=0;i<n;++i) {
		m.positions.insert(m.positions.end(),{Bits(float(i)),Bits(float(j)),Bits(lift*float(i*j))});
		m.normals.insert(m.normals.end(),{Bits(0),Bits(0),Bits(1)});
	}
	for (std::uint32_t j=0;j+1<n;++j) for (std::uint32_t i=0;i+1<n;++i) {
		const std::uint32_t a=i+n*j;
		m.indices.insert(m.indices.end(),{a,a+1,a+n+1, a,a+n+1,a+n});
	}
	return m;
}

void GoldenAndRoundTrip()
{
	std::string error;
	Bytes encoded;
	Check(EncodeMesh(Fixture(),Budget,encoded,error) && encoded==Golden(),"encoder matches independent golden bytes",error);
	MeshFrame decoded;
	Check(DecodeMesh(Golden(),Budget,decoded,error) && Same(decoded,Fixture()),"golden decodes to fixture",error);
	MeshTopology topology;
	Check(PeekMeshTopology(Golden(),topology,error) && topology.vertices==3 && topology.triangles==1 &&
		topology.digest=="9c6eb9ab5cc157f4fa4f21539d5fe086be26ef1824c92bc40d303e5c90b50254" &&
		topology.digest==MeshTopologyDigest(3,{0,1,2}),"topology header and digest",error);

	// Negative zero and other bit patterns survive; normals present.
	auto sheet=Sheet(5,.25f);
	sheet.positions[2]=0x80000000u;
	Bytes a,b;
	MeshFrame back;
	Check(EncodeMesh(sheet,Budget,a,error) && DecodeMesh(a,Budget,back,error) && Same(back,sheet) &&
		EncodeMesh(back,Budget,b,error) && a==b,"round trip is bit exact and canonical",error);

	// Fixed topology: positions change, digest does not; connectivity change alters it.
	MeshTopology t1,t2,t3;
	Bytes moved,rewired;
	auto other=Sheet(5,.75f);
	auto flipped=sheet;
	std::swap(flipped.indices[1],flipped.indices[2]);
	Check(EncodeMesh(other,Budget,moved,error) && EncodeMesh(flipped,Budget,rewired,error) &&
		PeekMeshTopology(a,t1,error) && PeekMeshTopology(moved,t2,error) && PeekMeshTopology(rewired,t3,error) &&
		t1.digest==t2.digest && t1.digest!=t3.digest && a!=moved,"topology digest detects fixed connectivity");

	MeshFrame empty;
	Bytes none;
	Check(EncodeMesh(empty,Budget,none,error) && DecodeMesh(none,Budget,back,error) && back.indices.empty(),
		"empty mesh is a valid frame",error);
}

void Refusals()
{
	std::string error;
	Bytes out{1,2,3};
	const Bytes keep=out;
	auto refuse=[&](MeshFrame m,const char* what) {
		Check(!EncodeMesh(m,Budget,out,error) && out==keep,what);
	};
	auto m=Fixture(); m.indices={0,1,3}; refuse(m,"index out of range refused");
	m=Fixture(); m.indices={0,1,1}; refuse(m,"degenerate triangle refused");
	m=Fixture(); m.positions[4]=0x7fc00000u; refuse(m,"NaN position refused");
	m=Fixture(); m.velocities[0]=0x7f800000u; refuse(m,"infinite velocity refused");
	m=Fixture(); m.velocityUnits.clear(); refuse(m,"velocities without units refused");
	m=Fixture(); m.velocities.clear(); refuse(m,"velocity units without velocities refused");
	m=Fixture(); m.normals={0}; refuse(m,"normal count mismatch refused");
	m=Fixture(); m.positions.pop_back(); refuse(m,"partial vertex refused");
	m=Fixture(); m.positionUnits=std::string("m\0",2); refuse(m,"NUL in units refused");
	m=Fixture(); m.positionUnits="A\xcc\x8a"; refuse(m,"non-NFC units refused");
	Check(!EncodeMesh(Fixture(),64,out,error) && out==keep,"encode budget refusal leaves output untouched");

	MeshFrame previous=Fixture(), decoded=previous;
	auto refuseDecode=[&](const Bytes& bytes,const char* what) {
		Check(!DecodeMesh(bytes,Budget,decoded,error) && Same(decoded,previous),what,error);
	};
	const auto golden=Golden();
	for (std::size_t n=0;n<golden.size();++n) {
		Bytes cut(golden.begin(),golden.begin()+static_cast<std::ptrdiff_t>(n));
		if (DecodeMesh(cut,Budget,decoded,error)) { Check(false,"truncated payload refused"); break; }
	}
	Check(Same(decoded,previous),"truncation leaves output untouched");
	auto g=golden; g.push_back(0); refuseDecode(g,"trailing byte refused");
	g=golden; g[8]=3; refuseDecode(g,"unknown version refused");
	g=golden; g[8]=2; refuseDecode(g,"a mesh.v1 body read as mesh.v2 refused");
	g=golden; g[12]=5; refuseDecode(g,"unknown flag refused");
	g=golden; g[0]='X'; refuseDecode(g,"bad magic refused");
	g=golden; g[30]^=1; refuseDecode(g,"forged topology digest refused");
	// Layout: digest at 24..55, vertex count 56, triangle count 60, indices 64..75.
	auto redigest=[](Bytes& b) {
		const auto hex=RISE::RISECBOR64::SHA256Hex(b.data()+56,20);
		for (std::size_t i=0;i<32;++i) b[24+i]=static_cast<std::uint8_t>(std::stoi(hex.substr(2*i,2),nullptr,16));
	};
	g=golden; redigest(g); Check(g==golden,"test re-digest reproduces the golden digest");
	g=golden; g[72]=3; redigest(g); refuseDecode(g,"index out of range refused with a consistent digest");
	g=golden; g[72]=1; redigest(g); refuseDecode(g,"degenerate triangle refused with a consistent digest");
	// Hostile counts must fail before allocating.
	g=golden; g[56]=0xff; g[57]=0xff; g[58]=0xff; g[59]=0x7f; refuseDecode(g,"hostile vertex count refused");
	g=golden; g[60]=0xff; g[61]=0xff; g[62]=0xff; g[63]=0xff; refuseDecode(g,"hostile triangle count refused");
	Check(!DecodeMesh(golden,golden.size(),decoded,error) && Same(decoded,previous),"decode budget charges input and output");
	MeshTopology topology;
	Check(!PeekMeshTopology(Bytes(golden.begin(),golden.begin()+40),topology,error),"peek refuses a truncated header");
}

void CacheAcceptsMesh()
{
	namespace fs=std::filesystem;
	const fs::path root=RISE::TestSupport::ScratchRunDir("rise_sim_mesh_","suite");
	std::string error;
	CacheDescription d;
	d.key=std::string(64,'3'); d.epoch=std::string(64,'4');
	d.producer="mesh-fixture"; d.producerVersion="1"; d.count=1;
	d.outputs={{"surface","mesh.v1",{{"position","m","f32x3"},{"velocity","m/s","f32x3"}}}};
	Bytes payload;
	Check(IsNativePayloadType("mesh.v1") && IsNativePayloadType("grid.v1") && IsNativePayloadType("mesh.v2") &&
		IsNativePayloadType("field.v1") && !IsNativePayloadType("mesh.v3") && IsNativeStaticType(MeshTopologyStaticType),
		"native payload registry");
	Check(EncodeMesh(Fixture(),Budget,payload,error),"encode cached mesh",error);
	{
		CacheWriter writer;
		Check(writer.Begin(root/"cache",d,"",false,Budget,error) && writer.Append(0,"surface",0,payload,error) &&
			writer.Seal(error),"write mesh cache",error);
	}
	CacheSnapshot snapshot;
	std::shared_ptr<const Bytes> bytes;
	MeshFrame decoded;
	Check(CacheSnapshot::Open(root/"cache",Budget,snapshot,error) &&
		snapshot.Read(0,"surface",Budget,bytes,error)==FrameStatus::Ready && DecodeMesh(*bytes,Budget,decoded,error) &&
		Same(decoded,Fixture()),"cache serves mesh.v1 payloads",error);
	// A cache without static payloads or evidence scope keeps the v1 manifest format.
	{
		std::ifstream f(root/"cache"/"manifest.cbor",std::ios::binary);
		const std::string text((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
		Check(text.find("rise.simulation.cache.v1")!=std::string::npos && text.find("statics")==std::string::npos,
			"a cache without statics keeps the v1 manifest");
	}
	std::error_code ignored;
	fs::remove_all(root,ignored);
}

// ---------------------------------------------------------------- mesh.v2

// Independent fixtures (tools: Python struct and hashlib from the wire table
// in docs/SIMULATION_MESH_FORMAT.md).
// (a) self-contained: the v1 fixture's triangle with velocities, inline
//     indices, a frame UV set "st" [1] and an attribute "thickness" [m].
Bytes GoldenV2Inline()
{
	return Hex(
		"524953454d455348020000000100000001006d03006d2f739c6eb9ab5cc157f4"
		"fa4f21539d5fe086be26ef1824c92bc40d303e5c90b502540300000001000000"
		"0000000001000000020000000000000000000000000000000000803f00000000"
		"000000000000000000000040000000bf00000000000000000000803f00000000"
		"000000000000803f0000000000000000000080bf010002007374010031000000"
		"00000000000000803f00000000000000000000803f01000900746869636b6e65"
		"737301006d016f12833a6f12033ba69b443b");
}
// (b) positions only, the connectivity and a static UV set "material" [m]
//     in a mesh.topology.v1 record referenced by its SHA-256.
Bytes GoldenV2Static()
{
	return Hex(
		"524953454d455348020000000400000001006d9c6eb9ab5cc157f4fa4f21539d"
		"5fe086be26ef1824c92bc40d303e5c90b502540300000001000000c64f0c9db3"
		"510d00e32bf4b45eea96371f630a79cea2766942e474c22f8ba9310000000000"
		"000000000000000000803f00000000000000000000000000000040000000bf00"
		"000000");
}
Bytes GoldenTopology()
{
	return Hex(
		"524953454d544f50010000000300000001000000000000000100000002000000"
		"010008006d6174657269616c01006d00000000000000000000803f0000000000"
		"00000000000040");
}
const char* GoldenTopologyDigest = "c64f0c9db3510d00e32bf4b45eea96371f630a79cea2766942e474c22f8ba931";

MeshFrame FixtureV2Inline()
{
	MeshFrame m=Fixture();
	m.uvSets.push_back({"st","1",{Bits(0),Bits(0),Bits(1),Bits(0),Bits(0),Bits(1)}});
	m.attributes.push_back({"thickness","m",1,{Bits(.001f),Bits(.002f),Bits(.003f)}});
	return m;
}
MeshFrame FixtureV2Static()
{
	MeshFrame m=Fixture();
	m.velocities.clear(); m.velocityUnits.clear();
	m.uvSets.push_back({"material","m",{Bits(0),Bits(0),Bits(1),Bits(0),Bits(0),Bits(2)}});
	return m;
}

bool SameV2(const MeshFrame& a,const MeshFrame& b)
{
	if (!Same(a,b) || a.uvSets.size()!=b.uvSets.size() || a.attributes.size()!=b.attributes.size()) return false;
	for (std::size_t i=0;i<a.uvSets.size();++i)
		if (a.uvSets[i].name!=b.uvSets[i].name || a.uvSets[i].units!=b.uvSets[i].units || a.uvSets[i].values!=b.uvSets[i].values)
			return false;
	for (std::size_t i=0;i<a.attributes.size();++i)
		if (a.attributes[i].name!=b.attributes[i].name || a.attributes[i].units!=b.attributes[i].units ||
			a.attributes[i].components!=b.attributes[i].components || a.attributes[i].values!=b.attributes[i].values)
			return false;
	return true;
}

// A resolver over a fixed set of static payloads (what a cache reader does).
StaticPayloadResolver Statics(std::vector<std::pair<std::string,Bytes>> statics,int* calls=nullptr)
{
	return [statics,calls](const std::string& digest,std::size_t budget,std::shared_ptr<const Bytes>& out,std::string& error) {
		if (calls) ++*calls;
		for (const auto& s : statics) if (s.first==digest) {
			if (s.second.size()>budget) { error="over budget"; return false; }
			out=std::make_shared<const Bytes>(s.second);
			return true;
		}
		error="undeclared";
		return false;
	};
}

void MeshV2()
{
	std::string error;
	Bytes frame,fixed;
	std::string digest;
	MeshStaticLayout inline_;
	Check(EncodeMeshV2(FixtureV2Inline(),inline_,Budget,frame,fixed,digest,error) && frame==GoldenV2Inline() &&
		fixed.empty() && digest.empty(),"self-contained mesh.v2 encoder matches the independent golden bytes",error);
	MeshFrame decoded;
	Check(DecodeMesh(GoldenV2Inline(),Budget,decoded,error) && SameV2(decoded,FixtureV2Inline()),
		"self-contained mesh.v2 golden decodes without a resolver",error);
	MeshTopology t;
	Check(PeekMeshTopology(GoldenV2Inline(),t,error) && t.version==2 && t.reference.empty() && t.vertices==3 &&
		t.triangles==1 && t.digest=="9c6eb9ab5cc157f4fa4f21539d5fe086be26ef1824c92bc40d303e5c90b50254",
		"mesh.v2 topology digest is the mesh.v1 digest of the same connectivity",error);

	MeshStaticLayout layout;
	layout.topology=true;
	layout.staticUVSets={"material"};
	Check(EncodeMeshV2(FixtureV2Static(),layout,Budget,frame,fixed,digest,error) && frame==GoldenV2Static() &&
		fixed==GoldenTopology() && digest==GoldenTopologyDigest &&
		digest==RISE::RISECBOR64::SHA256Hex(fixed),"static-topology encoder matches the independent golden bytes",error);
	Check(!DecodeMesh(GoldenV2Static(),Budget,decoded,error) && SameV2(decoded,FixtureV2Inline()),
		"a referencing frame is refused without a resolver, output untouched");
	int calls=0;
	const auto resolve=Statics({{GoldenTopologyDigest,GoldenTopology()}},&calls);
	Check(DecodeMesh(GoldenV2Static(),Budget,resolve,decoded,error) && SameV2(decoded,FixtureV2Static()) && calls==1,
		"static topology resolves through the resolver",error);
	std::vector<std::string> refs;
	Check(PeekMeshTopology(GoldenV2Static(),t,error) && t.reference==GoldenTopologyDigest &&
		MeshPayloadReferences(GoldenV2Static(),refs,error) && refs==std::vector<std::string>{GoldenTopologyDigest} &&
		MeshPayloadReferences(Golden(),refs,error) && refs.empty(),"references are readable from the header",error);
	// Canonical: re-encoding the decoded frame with the same layout reproduces both payloads.
	Bytes again,againFixed;
	Check(EncodeMeshV2(decoded,layout,Budget,again,againFixed,digest,error) && again==GoldenV2Static() &&
		againFixed==GoldenTopology(),"mesh.v2 round trip is canonical",error);

	// A prepared static record writes the golden frame without re-encoding or hashing the static payload.
	MeshStaticRecord record;
	Bytes prepared;
	Check(PrepareMeshStatic(FixtureV2Static(),layout,Budget,record,error) && record.payload==GoldenTopology() &&
		record.digest==GoldenTopologyDigest && record.topologyDigest==t.digest &&
		EncodeMeshV2(FixtureV2Static(),layout,Budget,record,prepared,error) && prepared==GoldenV2Static(),
		"a prepared static record encodes the identical golden frame",error);
	MeshStaticLayout inlineLayout;
	Check(!PrepareMeshStatic(FixtureV2Static(),inlineLayout,Budget,record,error) &&
		!EncodeMeshV2(FixtureV2Static(),inlineLayout,Budget,record,prepared,error),
		"a prepared static record needs a static-topology layout");

	// Verification failures.
	auto bad=GoldenTopology(); bad[16]=2; // T = 2 in the static record
	Check(!DecodeMesh(GoldenV2Static(),Budget,Statics({{GoldenTopologyDigest,bad}}),decoded,error),
		"a static record whose counts differ from the frame is refused",error);
	bad=GoldenTopology(); bad[28]=1; // indices {0,1,1}... index 2 -> 1
	Check(!DecodeMesh(GoldenV2Static(),Budget,Statics({{GoldenTopologyDigest,bad}}),decoded,error),
		"a static record whose connectivity differs from the frame's topology digest is refused",error);
	Check(!DecodeMesh(GoldenV2Static(),Budget,Statics({}),decoded,error),"an unresolvable reference is refused");
	Check(!DecodeMesh(GoldenV2Static(),GoldenV2Static().size()+GoldenTopology().size()+64,resolve,decoded,error),
		"the static payload is charged to the decode budget");
	// Name collision between a static and a frame UV set.
	MeshFrame clash=FixtureV2Static();
	clash.uvSets.push_back({"material","1",clash.uvSets[0].values});
	Check(!EncodeMeshV2(clash,layout,Budget,frame,fixed,digest,error),"duplicate UV-set names refused");
	MeshFrame unsorted=FixtureV2Inline();
	unsorted.attributes.push_back({"a","1",1,{Bits(1),Bits(2),Bits(3)}});
	Check(!EncodeMeshV2(unsorted,inline_,Budget,frame,fixed,digest,error),"unsorted attributes refused");
	MeshFrame wide=FixtureV2Inline();
	wide.attributes[0].components=17;
	wide.attributes[0].values.resize(51);
	Check(!EncodeMeshV2(wide,inline_,Budget,frame,fixed,digest,error),"attribute with more than 16 components refused");
	MeshStaticLayout loose;
	loose.staticUVSets={"st"};
	Check(!EncodeMeshV2(FixtureV2Inline(),loose,Budget,frame,fixed,digest,error),"static UV sets need a static topology");
	Check(!EncodeMesh(FixtureV2Inline(),Budget,frame,error),"mesh.v1 refuses UV sets and attributes");
	const auto golden=GoldenV2Inline();
	for (std::size_t n=0;n<golden.size();++n) {
		Bytes cut(golden.begin(),golden.begin()+static_cast<std::ptrdiff_t>(n));
		if (DecodeMesh(cut,Budget,decoded,error)) { Check(false,"truncated mesh.v2 refused"); break; }
	}
	auto g=golden; g.push_back(0);
	Check(!DecodeMesh(g,Budget,decoded,error),"trailing mesh.v2 byte refused");
	g=golden; g[12]=8;
	Check(!DecodeMesh(g,Budget,decoded,error),"unknown mesh.v2 flag refused");
}

// Static payloads through the disk cache: declared once, written once,
// verified like frames, budgeted, and required before a referencing frame.
void CacheStatics()
{
	namespace fs=std::filesystem;
	const fs::path root=RISE::TestSupport::ScratchRunDir("rise_sim_mesh_statics_","suite");
	std::string error;
	CacheDescription d;
	d.key=std::string(64,'5'); d.epoch=std::string(64,'6');
	d.producer="mesh-fixture"; d.producerVersion="2"; d.count=2;
	d.outputs={{"surface","mesh.v2",{{"position","m","f32x3"}}}};
	const fs::path dir=root/"cache";
	{
		CacheWriter writer;
		std::string digest;
		Check(writer.Begin(dir,d,"",false,Budget,error),"begin static cache",error);
		Check(!writer.Append(0,"surface",0,GoldenV2Static(),error) && error.find("undeclared static")!=std::string::npos,
			"a frame referencing an undeclared static payload is refused",error);
		Check(writer.AppendStatic(MeshTopologyStaticType,GoldenTopology(),digest,error) && digest==GoldenTopologyDigest,
			"static payload declared",error);
		Check(writer.AppendStatic(MeshTopologyStaticType,GoldenTopology(),digest,error) && writer.Snapshot().Statics().size()==1,
			"publishing a static payload again is a no-op",error);
		Check(!writer.AppendStatic("other.type",GoldenTopology(),digest,error),"a conflicting static declaration is refused");
		Check(writer.Append(0,"surface",0,GoldenV2Static(),error) && writer.Append(1,"surface",0.5,GoldenV2Static(),error) &&
			writer.Seal(error),"frames referencing the static payload append and seal",error);
		Check(writer.AppendStatic(MeshTopologyStaticType,GoldenTopology(),digest,error),
			"re-declaring an existing static payload on a sealed cache is idempotent",error);
	}
	int files=0;
	for (const auto& e : fs::directory_iterator(dir))
		if (e.path().extension()==".static") ++files;
	Check(files==1,"the static payload is stored once for both frames");
	CacheSnapshot snapshot;
	Check(CacheSnapshot::Open(dir,Budget,snapshot,error) && snapshot.Statics().size()==1 &&
		snapshot.Statics()[0].type==MeshTopologyStaticType && snapshot.Statics()[0].size==GoldenTopology().size(),
		"the manifest declares the static payload",error);
	std::shared_ptr<const Bytes> bytes,fixed;
	MeshFrame decoded;
	Check(snapshot.Read(1,"surface",Budget,bytes,error)==FrameStatus::Ready &&
		DecodeMesh(*bytes,Budget,snapshot.Resolver(),decoded,error) && SameV2(decoded,FixtureV2Static()),
		"a cached frame decodes through the snapshot's resolver",error);
	Check(snapshot.ReadStatic(GoldenTopologyDigest,GoldenTopology().size()-1,fixed,error)==FrameStatus::BudgetExceeded,
		"static reads honour the budget");
	Check(snapshot.ReadStatic(std::string(64,'a'),Budget,fixed,error)==FrameStatus::Unavailable,"an undeclared static is unavailable");
	// Tamper with the stored static payload: verified like a frame.
	{
		const auto path=dir/(std::string(GoldenTopologyDigest)+".static");
		fs::permissions(path,fs::perms::owner_write,fs::perm_options::add);
		Bytes forged=GoldenTopology(); forged.back()^=1;
		std::ofstream f(path,std::ios::binary|std::ios::trunc);
		f.write(reinterpret_cast<const char*>(forged.data()),static_cast<std::streamsize>(forged.size()));
	}
	Check(snapshot.ReadStatic(GoldenTopologyDigest,Budget,fixed,error)==FrameStatus::Corrupt,"a tampered static payload is corrupt");
	Check(!DecodeMesh(*bytes,Budget,snapshot.Resolver(),decoded,error),"a frame over a tampered static payload is refused");
	std::error_code ignored;
	fs::remove_all(root,ignored);
}
}

int Run()
{
	GoldenAndRoundTrip();
	Refusals();
	CacheAcceptsMesh();
	MeshV2();
	CacheStatics();
	if (failures) { std::fprintf(stderr,"%d mesh codec check(s) failed\n",failures); return 1; }
	std::printf("Simulation mesh codec checks passed\n");
	return 0;
}

} // namespace Suite_SimulationMeshTest

// ============================================================================
//  Sub-suite: SimulationPointsTest (from SimulationPointsTest.cpp)
// ============================================================================
namespace Suite_SimulationPointsTest {
// points.v1 codec (particle sets, simulation M7 prerequisites): independent
// golden bytes, round trip, canonicality, refusals, budgets, the per-point
// domain digest, and the disk cache and in-memory publisher accepting the
// payload type.


using namespace RISE::Simulation;

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures = 0;
constexpr std::size_t Budget = 16*1024*1024;

void Check(bool condition, const char* message, const std::string& detail = {})
{
	if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s %s\n", message, detail.c_str()); }
}

Bytes Hex(const char* hex)
{
	auto digit = [](char c) { return c >= 'a' ? c-'a'+10 : c-'0'; };
	Bytes result;
	for (const char* p = hex; *p; p += 2) result.push_back(static_cast<std::uint8_t>(16*digit(p[0])+digit(p[1])));
	return result;
}

std::uint32_t Bits(float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; }
std::vector<std::uint32_t> Bits(std::initializer_list<float> xs)
{
	std::vector<std::uint32_t> v;
	for (float x : xs) v.push_back(Bits(x));
	return v;
}

// Independent fixtures from the wire table (Python struct.pack '<': 8s, I, I,
// H-prefixed text, I count, [f uniform radius], [Q ids], f samples, H
// attribute count, per attribute text, text, B, f samples), hashlib for the
// domain digests.  Script: docs/SIMULATION_POINTS_FORMAT.md.
// A: 2 points, ids 7 and 42, velocities m/s, per-point radii, attributes
// color (1, x3) and temperature (K, x1).
Bytes GoldenA()
{
	return Hex(
		"52495345504e5453010000000700000001006d03006d2f730200000007000000000000002a000000000000000000803f"
		"0000004000004040000000bf0000803e000000000000003f000000000000000000000000000080bf000000400ad7233c"
		"0ad7a33c02000500636f6c6f72010031030000803f0000003f0000000000000000000000000000803f0b0074656d7065"
		"72617475726501004b01000096430040af43");
}
const char* DomainA = "0f8a54182deb4e937a3d30287ee1dfa879d68d87768d638f2ee78dc9cf97d8ff";
// B: 1 point at (0, 1, 0), uniform radius 0.05, nothing else.
Bytes GoldenB() { return Hex("52495345504e5453010000000800000001006d01000000cdcc4c3d000000000000803f000000000000"); }
const char* DomainB = "3695fc5961dab4c804313662c5662248a3536224fb1dd93f8fb23304c437ff0c";

PointsFrame FixtureA()
{
	PointsFrame f;
	f.lengthUnits = "m";
	f.velocityUnits = "m/s";
	f.ids = {7, 42};
	f.positions = Bits({1, 2, 3, -0.5f, 0.25f, 0});
	f.velocities = Bits({0.5f, 0, 0, 0, -1, 2});
	f.radii = Bits({0.01f, 0.02f});
	f.attributes = {{"color", "1", 3, Bits({1, 0.5f, 0, 0, 0, 1})}, {"temperature", "K", 1, Bits({300, 350.5f})}};
	return f;
}

PointsFrame FixtureB()
{
	PointsFrame f;
	f.positions = Bits({0, 1, 0});
	f.hasUniformRadius = true;
	f.uniformRadius = Bits(0.05f);
	return f;
}

bool Same(const PointsFrame& a, const PointsFrame& b)
{
	if (a.lengthUnits != b.lengthUnits || a.velocityUnits != b.velocityUnits || a.positions != b.positions ||
		a.velocities != b.velocities || a.radii != b.radii || a.hasUniformRadius != b.hasUniformRadius ||
		a.uniformRadius != b.uniformRadius || a.ids != b.ids || a.attributes.size() != b.attributes.size()) return false;
	for (std::size_t i = 0; i < a.attributes.size(); ++i) {
		const auto& x = a.attributes[i];
		const auto& y = b.attributes[i];
		if (x.name != y.name || x.units != y.units || x.components != y.components || x.values != y.values) return false;
	}
	return true;
}

CacheDescription Description(const char* producer)
{
	CacheDescription d;
	d.producer = producer; d.producerVersion = "1";
	d.count = 2; d.interval = 0.5;
	d.outputs = {{"particles", PointsCodec, {{"position", "m", "f32x3"}, {"radius", "m", "f32"}}}};
	std::string key, error;
	MakeCacheKey(producer, "1", RISE::RISECBOR64::Value::MapValue({}), {}, key, error);
	d.key = key;
	d.epoch = DeriveEpoch(key, "");
	return d;
}
}

int Run()
{
	std::string error;
	// Golden bytes, both directions, both fixtures.
	{
		const std::pair<PointsFrame, Bytes> cases[] = {{FixtureA(), GoldenA()}, {FixtureB(), GoldenB()}};
		for (const auto& c : cases) {
			Bytes encoded;
			Check(EncodePoints(c.first, Budget, encoded, error), "encode fixture", error);
			Check(encoded == c.second, "encoding equals the independent golden fixture");
			PointsFrame decoded;
			Check(DecodePoints(c.second, Budget, decoded, error) && Same(decoded, c.first), "golden decodes to the fixture", error);
			Bytes again;
			Check(EncodePoints(decoded, Budget, again, error) && again == c.second, "decode then encode is the identity");
		}
		PointsHeader h;
		Check(PeekPoints(GoldenA(), h, error) && h.count == 2 && h.ids && h.velocities && h.radii && !h.uniformRadius,
			"peek reads the header facts", error);
		Check(PeekPoints(GoldenB(), h, error) && h.count == 1 && !h.ids && h.uniformRadius, "peek, uniform radius", error);
		Check(PointsDomain(FixtureA()) == DomainA, "domain digest of the id words (hashlib)");
		Check(PointsDomain(FixtureB()) == DomainB, "domain digest of the position words without ids (hashlib)");
		auto moved = FixtureA();
		moved.positions[0] = Bits(9.f);
		Check(PointsDomain(moved) == DomainA, "with ids the domain does not depend on positions");
	}
	// Refusals on encode (never silently changed); output untouched.
	{
		Bytes out{1, 2, 3};
		auto refuse = [&](PointsFrame f, const char* what) {
			Check(!EncodePoints(f, Budget, out, error) && out == Bytes({1, 2, 3}), what);
		};
		auto f = FixtureA(); f.ids = {42, 7}; refuse(f, "decreasing ids refused");
		f = FixtureA(); f.ids = {7, 7}; refuse(f, "repeated ids refused");
		f = FixtureA(); f.ids = {7}; refuse(f, "id count mismatch refused");
		f = FixtureA(); f.radii[1] = Bits(-0.02f); refuse(f, "negative radius refused");
		f = FixtureA(); f.radii[1] = 0x80000000u; refuse(f, "negative zero radius refused");
		f = FixtureA(); f.hasUniformRadius = true; f.uniformRadius = Bits(0.1f); refuse(f, "uniform and per-point radius refused");
		f = FixtureB(); f.uniformRadius = Bits(INFINITY); refuse(f, "nonfinite uniform radius refused");
		f = FixtureB(); f.hasUniformRadius = false; refuse(f, "uniform radius bits without the flag refused");
		f = FixtureA(); f.positions[4] = Bits(NAN); refuse(f, "nonfinite position refused");
		f = FixtureA(); f.velocities.pop_back(); refuse(f, "velocity count mismatch refused");
		f = FixtureA(); f.velocityUnits.clear(); refuse(f, "velocities without units refused");
		f = FixtureB(); f.velocityUnits = "m/s"; refuse(f, "velocity units without velocities refused");
		f = FixtureA(); f.positions.pop_back(); refuse(f, "positions not xyz refused");
		f = FixtureA(); std::swap(f.attributes[0], f.attributes[1]); refuse(f, "unsorted attributes refused");
		f = FixtureA(); f.attributes[1].name = "color"; refuse(f, "duplicate attribute names refused");
		f = FixtureA(); f.attributes[0].name = "radius"; refuse(f, "reserved attribute name refused");
		f = FixtureA(); f.attributes[0].components = 17; refuse(f, "17 components refused");
		f = FixtureA(); f.attributes[0].values.pop_back(); refuse(f, "attribute count mismatch refused");
		f = FixtureA(); f.lengthUnits.clear(); refuse(f, "empty units refused");
		f = FixtureA(); f.attributes[0].units = std::string("e\xcc\x81", 3); refuse(f, "non-NFC units refused");
		Check(!EncodePoints(FixtureA(), 64, out, error) && out == Bytes({1, 2, 3}), "encode over budget refused", error);
		PointsFrame empty;
		Check(EncodePoints(empty, Budget, out, error), "an empty point set is valid", error);
		PointsFrame back = FixtureA();
		Check(DecodePoints(out, Budget, back, error) && back.Count() == 0 && back.ids.empty(), "the empty set round-trips", error);
	}
	// Refusals on decode; failed decodes leave the output untouched.
	{
		const Bytes g = GoldenA();
		PointsFrame out = FixtureB();
		for (std::size_t cut = 0; cut < g.size(); ++cut) {
			Bytes t(g.begin(), g.begin() + static_cast<std::ptrdiff_t>(cut));
			if (DecodePoints(t, Budget, out, error)) { Check(false, "truncated payload decodes"); break; }
		}
		Check(Same(out, FixtureB()), "failed decodes leave the output untouched");
		Bytes trailing = g; trailing.push_back(0);
		Check(!DecodePoints(trailing, Budget, out, error), "trailing bytes refused");
		Bytes version = g; version[8] = 2;
		Check(!DecodePoints(version, Budget, out, error), "unknown version refused");
		Bytes flags = g; flags[12] |= 0x10;
		Check(!DecodePoints(flags, Budget, out, error), "unknown flag refused");
		Bytes both = GoldenB(); both[12] |= 0x04;
		Check(!DecodePoints(both, Budget, out, error), "uniform and per-point radius flags together refused");
		Bytes count = g;   // count at offset 16 + 3 + 5 = 24
		count[24] = 0xff; count[25] = 0xff; count[26] = 0xff; count[27] = 0x7f;
		Check(!DecodePoints(count, Budget, out, error), "point count beyond the payload refused before allocating");
		Bytes ids = g;     // ids at 28 (7) and 36 (42): make them equal
		ids[36] = 7;
		Check(!DecodePoints(ids, Budget, out, error), "non-increasing ids refused on decode");
		Bytes radius = g;  // radii at 28 + 16 + 24 + 24 = 92
		radius[95] |= 0x80;
		Check(!DecodePoints(radius, Budget, out, error), "negative radius refused on decode");
		Bytes comps = g;   // first attribute's component byte: 92 + 8 + 2 + 2 + 5 + 2 + 1 = 112
		comps[112] = 0;
		Check(!DecodePoints(comps, Budget, out, error), "zero components refused on decode");
		Check(!DecodePoints(g, 64, out, error), "budget below the payload refused", error);
		Check(Same(out, FixtureB()), "output still untouched");
		// A large set: bounded and exact.
		PointsFrame big;
		const std::size_t n = 100000;
		big.positions.resize(3*n);
		big.ids.resize(n);
		for (std::size_t i = 0; i < n; ++i) {
			big.ids[i] = 3*i + 1;
			for (int k = 0; k < 3; ++k) big.positions[3*i + k] = Bits(float(i)*0.001f + float(k));
		}
		big.hasUniformRadius = true;
		big.uniformRadius = Bits(0.002f);
		Bytes wire;
		PointsFrame back;
		Check(EncodePoints(big, Budget, wire, error) && wire.size() == 16 + 3 + 4 + 4 + 8*n + 12*n + 2, "large set encodes", error);
		Check(DecodePoints(wire, Budget, back, error) && Same(back, big), "large set round-trips", error);
		Check(!DecodePoints(wire, wire.size() + 8*n, back, error), "large set over a too-small budget refused");
	}
	// The disk cache accepts points.v1 frames and serves them back verified.
	{
		namespace fs = std::filesystem;
		const fs::path root = RISE::TestSupport::ScratchRunDir("rise_sim_points_", "cache");
		const CacheDescription d = Description("test.points");
		CacheWriter writer;
		Check(writer.Begin(root, d, "", false, Budget, error), "begin a points cache", error);
		Bytes f0, f1;
		EncodePoints(FixtureA(), Budget, f0, error);
		EncodePoints(FixtureB(), Budget, f1, error);
		Check(writer.Append(0, "particles", 0.0, f0, error) && writer.Append(1, "particles", 0.5, f1, error) && writer.Seal(error),
			"append and seal points frames", error);
		CacheSnapshot snapshot;
		Check(CacheSnapshot::Open(root, Budget, snapshot, error) && snapshot.Complete(), "reopen", error);
		std::shared_ptr<const Bytes> read;
		PointsFrame back;
		Check(snapshot.Read(0, "particles", Budget, read, error) == FrameStatus::Ready && read && *read == f0 &&
			DecodePoints(*read, Budget, back, error) && Same(back, FixtureA()), "the cache serves points.v1 back", error);
		std::error_code ec;
		fs::remove_all(root, ec);
	}
	// The in-memory publisher accepts and serves the type.
	{
		MemoryPublisher publisher;
		publisher.Reset(Description("test.points.memory"));
		Bytes f0;
		EncodePoints(FixtureA(), Budget, f0, error);
		Check(publisher.Publish(0, "particles", 0.0, std::make_shared<const Bytes>(f0), {}, error), "publish points frame", error);
		std::shared_ptr<const Bytes> read;
		Check(publisher.Current()->Read(0, "particles", Budget, read, error) == FrameStatus::Ready && read && *read == f0,
			"the memory snapshot serves points.v1", error);
	}
	if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
	std::printf("SimulationPointsTest: all checks passed\n");
	return 0;
}

} // namespace Suite_SimulationPointsTest

// ============================================================================
//  Sub-suite: SimulationTransformTest (from SimulationTransformTest.cpp)
// ============================================================================
namespace Suite_SimulationTransformTest {
// transform.v1 codec (rigid bodies, simulation M6): independent golden bytes,
// round trip, canonicality, refusals, budgets, quaternion helpers, the body
// domain digest, and a cache accepting the payload type.


using namespace RISE::Simulation;

namespace {
using Bytes = std::vector<std::uint8_t>;
int failures = 0;
constexpr std::size_t Budget = 16*1024*1024;

void Check(bool condition, const char* message, const std::string& detail = {})
{
	if (!condition) { ++failures; std::fprintf(stderr, "FAIL: %s %s\n", message, detail.c_str()); }
}

Bytes Hex(const char* hex)
{
	auto digit = [](char c) { return c >= 'a' ? c-'a'+10 : c-'0'; };
	Bytes result;
	for (const char* p = hex; *p; p += 2) result.push_back(static_cast<std::uint8_t>(16*digit(p[0])+digit(p[1])));
	return result;
}

// Independent fixture from the wire table (Python struct.pack '<' with H, d,
// I and 13d per body): units "m", time 0.5, bodies "a" and "b".
Bytes Golden()
{
	return Hex(
		"524953455452464d0100000001006d000000000000e03f020000000100610000"
		"00000000f03f00000000000000400000000000000840000000000000f03f0000"
		"00000000000000000000000000000000000000000000000000000000e03f0000"
		"0000000000000000000000000000000000000000000000000000000000000000"
		"00000000f03f010062000000000000f0bf0000000000000000000000000000d0"
		"3f000000000000e03f000000000000e03f000000000000e03f000000000000e0"
		"3f00000000000000000000000000000000000000000000000000000000000000"
		"00000000000000f03f0000000000000000");
}

TransformFrame Fixture()
{
	TransformFrame f;
	f.lengthUnits = "m";
	f.time = 0.5;
	TransformBody a;
	a.name = "a"; a.position = {{1, 2, 3}}; a.velocity = {{0.5, 0, 0}}; a.angularVelocity = {{0, 0, 1}};
	TransformBody b;
	b.name = "b"; b.position = {{-1, 0, 0.25}}; b.orientation = {{0.5, 0.5, 0.5, 0.5}}; b.angularVelocity = {{0, 1, 0}};
	f.bodies = {a, b};
	return f;
}

bool Same(const TransformFrame& a, const TransformFrame& b)
{
	if (a.lengthUnits != b.lengthUnits || a.time != b.time || a.bodies.size() != b.bodies.size()) return false;
	for (std::size_t i = 0; i < a.bodies.size(); ++i) {
		const auto& x = a.bodies[i];
		const auto& y = b.bodies[i];
		if (x.name != y.name || x.position != y.position || x.orientation != y.orientation || x.velocity != y.velocity ||
			x.angularVelocity != y.angularVelocity) return false;
	}
	return true;
}
}

int Run()
{
	std::string error;
	// Golden bytes, both directions.
	{
		Bytes encoded;
		Check(EncodeTransforms(Fixture(), Budget, encoded, error), "encode fixture", error);
		Check(encoded == Golden(), "encoding equals the independent golden fixture");
		TransformFrame decoded;
		Check(DecodeTransforms(Golden(), Budget, decoded, error) && Same(decoded, Fixture()), "golden decodes to the fixture", error);
		Bytes again;
		Check(EncodeTransforms(decoded, Budget, again, error) && again == Golden(), "decode then encode is the identity");
	}
	// Refusals on encode (never silently changed).
	{
		auto bad = Fixture();
		bad.bodies[0].orientation = {{0.9, 0, 0, 0}};
		Bytes out{1, 2, 3};
		Check(!EncodeTransforms(bad, Budget, out, error) && out == Bytes({1, 2, 3}), "non-unit quaternion refused, output untouched");
		bad = Fixture();
		bad.bodies[1].orientation = {{-0.5, -0.5, -0.5, -0.5}};
		Check(!EncodeTransforms(bad, Budget, out, error), "negative-hemisphere quaternion refused");
		bad = Fixture();
		std::swap(bad.bodies[0], bad.bodies[1]);
		Check(!EncodeTransforms(bad, Budget, out, error), "unsorted bodies refused");
		bad = Fixture();
		bad.bodies[1].name = "a";
		Check(!EncodeTransforms(bad, Budget, out, error), "duplicate body names refused");
		bad = Fixture();
		bad.bodies[0].velocity[1] = std::nan("");
		Check(!EncodeTransforms(bad, Budget, out, error), "nonfinite sample refused");
		bad = Fixture();
		bad.time = INFINITY;
		Check(!EncodeTransforms(bad, Budget, out, error), "nonfinite time refused");
		bad = Fixture();
		bad.lengthUnits.clear();
		Check(!EncodeTransforms(bad, Budget, out, error), "empty units refused");
		bad = Fixture();
		bad.bodies[0].name = std::string("e\xcc\x81", 3); // e + combining acute: not NFC
		Check(!EncodeTransforms(bad, Budget, out, error), "non-NFC name refused");
		TransformFrame empty;
		Check(EncodeTransforms(empty, Budget, out, error), "an empty body set is valid", error);
		TransformFrame back;
		Check(DecodeTransforms(out, Budget, back, error) && back.bodies.empty(), "the empty set round-trips", error);
	}
	// Refusals on decode.
	{
		const Bytes g = Golden();
		TransformFrame out = Fixture();
		out.time = 7;
		for (std::size_t cut = 0; cut < g.size(); cut += 7) {
			Bytes t(g.begin(), g.begin() + static_cast<std::ptrdiff_t>(cut));
			if (DecodeTransforms(t, Budget, out, error)) { Check(false, "truncated payload decodes"); break; }
		}
		Check(out.time == 7, "failed decodes leave the output untouched");
		Bytes trailing = g;
		trailing.push_back(0);
		Check(!DecodeTransforms(trailing, Budget, out, error), "trailing bytes refused");
		Bytes version = g;
		version[8] = 2;
		Check(!DecodeTransforms(version, Budget, out, error), "unknown version refused");
		Bytes count = g;
		count[23] = 0xff; count[24] = 0xff; count[25] = 0xff; count[26] = 0x7f;   // body count at offset 23
		Check(!DecodeTransforms(count, Budget, out, error), "body count beyond the payload refused before allocating");
		Bytes sign = g;
		// Body b's w (offset of b's orientation): negate the whole quaternion's w only -> non-unit or sign-wrong.
		const std::size_t bOrientation = 27 + 2 + 1 + 13*8 + 2 + 1 + 3*8;
		sign[bOrientation + 7] ^= 0x80;
		Check(!DecodeTransforms(sign, Budget, out, error), "non-canonical quaternion refused on decode");
		Check(!DecodeTransforms(g, 64, out, error), "budget below the payload refused", error);
	}
	// Quaternion helpers.
	{
		std::array<double,4> q{{-2, 0, 0, 2}};
		Check(CanonicalQuaternion(q) && std::fabs(q[0] - std::sqrt(0.5)) < 1e-15 && q[3] < 0, "canonical: unit, w > 0");
		std::array<double,4> zero{{0, 0, 0, 0}};
		Check(!CanonicalQuaternion(zero), "zero quaternion refused");
		std::array<double,4> r{{0.3, -0.5, 0.7, 0.4}};
		CanonicalQuaternion(r);
		const auto m = QuaternionMatrix(r);
		const auto back = MatrixQuaternion(m);
		double diff = 0;
		for (int k = 0; k < 4; ++k) diff = std::max(diff, std::fabs(back[k] - r[k]));
		Check(diff < 1e-14, "matrix -> quaternion inverts quaternion -> matrix", std::to_string(diff));
		// 180 degrees about x: w = 0, x > 0.
		const auto flip = MatrixQuaternion({{1, 0, 0, 0, -1, 0, 0, 0, -1}});
		Check(flip[0] == 0 && flip[1] == 1, "half turn about x is (0, 1, 0, 0)");
	}
	// Body domain digest: names order-sensitive, deterministic, 64 hex digits.
	{
		const auto d1 = TransformBodyDomain({"a", "b"}), d2 = TransformBodyDomain({"a", "b"}), d3 = TransformBodyDomain({"a", "c"});
		Check(d1.size() == 64 && d1 == d2 && d1 != d3, "body domain digest");
	}
	// The cache accepts transform.v1 frames and serves them back verified.
	{
		namespace fs = std::filesystem;
		const fs::path root = RISE::TestSupport::ScratchRunDir("rise_sim_transform_", "cache");
		CacheDescription d;
		d.producer = "test.transforms"; d.producerVersion = "1";
		d.count = 2; d.interval = 0.5;
		d.outputs = {{"bodies", TransformCodec, {{"position", "m", "f64x3"}}}};
		std::string key;
		Check(MakeCacheKey("test.transforms", "1", RISE::RISECBOR64::Value::MapValue({}), {}, key, error), "key", error);
		d.key = key;
		d.epoch = DeriveEpoch(key, "");
		CacheWriter writer;
		Check(writer.Begin(root, d, "", false, Budget, error), "begin a transform cache", error);
		Bytes f0, f1;
		auto a = Fixture();
		a.time = 0;
		EncodeTransforms(a, Budget, f0, error);
		a.time = 0.5;
		EncodeTransforms(a, Budget, f1, error);
		Check(writer.Append(0, "bodies", 0.0, f0, error) && writer.Append(1, "bodies", 0.5, f1, error) && writer.Seal(error),
			"append and seal transform frames", error);
		CacheSnapshot snapshot;
		Check(CacheSnapshot::Open(root, Budget, snapshot, error) && snapshot.Complete(), "reopen", error);
		std::shared_ptr<const Bytes> read;
		TransformFrame back;
		Check(snapshot.Read(1, "bodies", Budget, read, error) == FrameStatus::Ready && read && *read == f1 &&
			DecodeTransforms(*read, Budget, back, error) && back.time == 0.5, "the cache serves transform.v1 back", error);
		std::error_code ec;
		fs::remove_all(root, ec);
	}
	if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
	std::printf("SimulationTransformTest: all checks passed\n");
	return 0;
}

} // namespace Suite_SimulationTransformTest

// ============================================================================
//  Sub-suite: SimulationVDBImportTest (from SimulationVDBImportTest.cpp)
// ============================================================================
namespace Suite_SimulationVDBImportTest {

#if defined(RISE_ENABLE_OPENVDB)
#include <openvdb/io/File.h>
#include <chrono>

namespace {
using namespace RISE::Simulation;
namespace fs=std::filesystem;
constexpr std::size_t Budget=64u<<20;

void WriteFixture(const fs::path& path,float hot,unsigned compression=openvdb::io::COMPRESS_BLOSC|openvdb::io::COMPRESS_ACTIVE_MASK)
{
	auto scalar=openvdb::FloatGrid::create(0.0f);
	scalar->setName("density");
	auto matrix=openvdb::math::Mat4d::identity();
	matrix(0,1)=0.5;
	matrix.setTranslation(openvdb::Vec3d(10,-4,2));
	scalar->setTransform(openvdb::math::Transform::createLinearTransform(matrix));
	scalar->tree().setValueOn(openvdb::Coord(-2,3,0),0.0f);
	scalar->tree().setValueOff(openvdb::Coord(-1,3,0),hot);
	scalar->tree().addTile(1,openvdb::Coord(8,0,0),0.125f,false);
	auto velocity=openvdb::Vec3fGrid::create(openvdb::Vec3f(0,0,0));
	velocity->setName("velocity");
	velocity->tree().setValueOn(openvdb::Coord(3,-1,2),openvdb::Vec3f(-2,1,4));
	openvdb::io::File file(path.string());
	file.setCompression(compression);
	file.write(openvdb::GridPtrVec{velocity,scalar});
	file.close();
}

void Require(bool condition,const char* invariant)
{
	if (!condition) throw std::runtime_error(invariant);
}

int Import(const fs::path& dir,const fs::path& a,const fs::path& b,const std::string& unit)
{
	std::vector<std::string> args{"rise-cache-import","--vdb",dir.string(),"0.125",
		"velocity=m/s","density="+unit,"--",a.string(),b.string()};
	std::vector<char*> ptrs;
	for (auto& arg:args) ptrs.push_back(arg.data());
	return ImportForeignVDB(static_cast<int>(ptrs.size()),ptrs.data());
}

// Independent file-index fixture with two root tiles and no leaf buffers.
// Invalid variants are presented only to the non-allocating archive scanner.
void CheckArchiveBounds()
{
	std::string bytes;
	auto word=[&](std::uint64_t value,unsigned width) {
		for (unsigned i=0;i<width;++i) bytes.push_back(static_cast<char>(value>>(8*i)));
	};
	auto name=[&](const std::string& v) { word(v.size(),4); bytes+=v; };
	word(0x56444220,8); word(225,4); word(14,4); word(0,4); word(1,1);
	bytes+=std::string(36,'0'); word(0,4); word(1,4);
	name("test"); name("Tree_float_5_4_3"); name("");
	const auto index=bytes.size(); bytes.resize(index+24);
	word(0,4); word(0,4); name("UniformScaleMap"); bytes+=std::string(120,0);
	word(1,4); word(0,4);
	const auto count=bytes.size();
	word(2,4); word(0,4);
	const auto first=bytes.size();
	word(0xfffff000u,4); word(0,4); word(0,4); word(0,4); word(0,1);
	word(0,4); word(0,4); word(0,4); word(0,4); word(1,1);
	auto patch=[](std::string& s,std::size_t offset,std::uint64_t v,unsigned width) {
		for (unsigned i=0;i<width;++i) s[offset+i]=static_cast<char>(v>>(8*i));
	};
	patch(bytes,index,index+24,8); patch(bytes,index+8,bytes.size(),8); patch(bytes,index+16,bytes.size(),8);
	VDBArchiveBounds(bytes).Check();
	auto reject=[&](const std::string& sample,std::uint64_t budget=4ull<<30) {
		try { VDBArchiveBounds(sample,budget).Check(); }
		catch (const std::runtime_error&) { return; }
		throw std::runtime_error("invalid or over-budget VDB passed archive preflight");
	};
	reject(bytes,32);
	for (const auto& field:std::vector<std::pair<std::size_t,std::uint32_t>>{
			{count,0xffffffffu},{first,0},{first,0xfffff001u},{first,4096},
			{index+8,0},{57,0xffffffffu},{61,0xffffffffu}}) {
		auto bad=bytes;
		patch(bad,field.first,field.second,4);
		reject(bad);
	}
	reject(bytes.substr(0,bytes.size()-1));
}

void Run(const fs::path& root)
{
	openvdb::initialize();
	CheckArchiveBounds();
	for (const unsigned flags:{0u,1u,2u,3u,4u,6u}) {
		const auto path=root/("compression-"+std::to_string(flags)+".vdb");
		WriteFixture(path,2,flags);
		auto bytes=ForeignVDB::ReadSource(path);
		VDBArchiveBounds(bytes).Check();
		Require(DecodeVDBPreimage(bytes)->size()==2,"supported compressor round trip");
	}
	const auto a=root/"a.vdb", b=root/"b.vdb", dir=root/"cache";
	WriteFixture(a,2); WriteFixture(b,4);
	Require(Import(dir,a,b,"kg/m3")==0,"whole foreign sequence imports");
	CacheSnapshot cache;
	std::string error;
	Require(CacheSnapshot::Open(dir,Budget,cache,error),"published cache opens");
	const auto& d=cache.Description();
	Require(cache.Complete() && d.fidelity=="preview" && d.evidence.empty() && d.count==2 &&
		d.interval==0.125 && d.producer=="external.vdb","foreign lineage and declared times");
	Require(cache.Entries().size()==2 && cache.Entries()[0].time==0 && cache.Entries()[1].time==0.125 &&
		cache.Entries()[0].digest!=cache.Entries()[1].digest,"inactive nonbackground changes second payload");
	for (std::int64_t i=0;i<2;++i) {
		std::shared_ptr<const Bytes> payload;
		GridFrame frame;
		Require(cache.Read(i,"fields",Budget,payload,error)==FrameStatus::Ready &&
			DecodeGrid(*payload,Budget,frame,error) && frame.channels.size()==2,"verify foreign payload");
		const auto& c=frame.channels[0];
		Require(c.name=="density" && c.units=="kg/m3" && c.origin==std::array<std::int32_t,3>{{-2,0,0}} &&
			c.dimensions==std::array<std::uint32_t,3>{{18,8,8}},"signed domain includes inactive tile");
		Require(c.indexToWorld[4]==0.5 && c.indexToWorld[3]==10 && c.indexToWorld[7]==-4 &&
			c.indexToWorld[11]==2,"transpose affine VDB mapping into column-vector convention");
		Require(c.blocks.size()==2 && c.blocks[0].active==Bytes{1} && c.blocks[0].values.size()==2 &&
			c.blocks[0].values[0]==0 && c.blocks[0].values[1]==(i==0?0x40000000u:0x40800000u),
			"active background and inactive nonbackground remain distinct");
		Require(c.blocks[1].constant && c.blocks[1].active==Bytes{0} &&
			c.blocks[1].values==std::vector<std::uint32_t>{0x3e000000},"inactive uniform tile stays compact");
		const auto& v=frame.channels[1];
		Require(v.name=="velocity" && v.components==3 && v.blocks.size()==1 &&
			v.blocks[0].values==std::vector<std::uint32_t>{0xc0000000,0x3f800000,0x40800000},
			"vec3f channel order and bits");
	}
	Require(Import(dir,a,b,"kg/m3")==0,"identical offline import revalidates sealed output");
	Require(Import(dir,b,a,"kg/m3")!=0,"input order participates in cache key");
	Require(Import(dir,a,b,"g/m3")!=0,"declared units participate in cache key");
	CacheSnapshot after;
	Require(CacheSnapshot::Open(dir,Budget,after,error) && after.Digest()==cache.Digest(),
		"mismatched import cannot replace a sealed cache");
}
}
#endif

int Run()
{
#if defined(RISE_ENABLE_OPENVDB)
	const auto stamp=std::chrono::steady_clock::now().time_since_epoch().count();
	auto dir=fs::temp_directory_path()/("rise-foreign-vdb-"+std::to_string(stamp));
	if (!fs::create_directory(dir)) return 1;
	int result=0;
	try { Run(dir); }
	catch (const std::exception& e) { std::fprintf(stderr,"FAIL: %s\n",e.what()); result=1; }
	std::error_code ec;
	fs::remove_all(dir,ec);
	if (!result) std::puts("SimulationVDBImportTest passed");
	return result;
#else
	std::puts("SimulationVDBImportTest skipped: worker built without OpenVDB");
	return 0;
#endif
}

} // namespace Suite_SimulationVDBImportTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SimulationFieldTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationFieldTest] ---\n");
		const int rc = Suite_SimulationFieldTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationFieldTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationGridTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationGridTest] ---\n");
		const int rc = Suite_SimulationGridTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationGridTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationMeshTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationMeshTest] ---\n");
		const int rc = Suite_SimulationMeshTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationMeshTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationPointsTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationPointsTest] ---\n");
		const int rc = Suite_SimulationPointsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationPointsTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationTransformTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationTransformTest] ---\n");
		const int rc = Suite_SimulationTransformTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationTransformTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationVDBImportTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationVDBImportTest] ---\n");
		const int rc = Suite_SimulationVDBImportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationVDBImportTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SimulationCodecSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
