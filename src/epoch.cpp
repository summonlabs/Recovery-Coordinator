#include "recovery/epoch.hpp"

#include "recovery/json.hpp"

namespace recovery {

AuthorityRef::AuthorityRef(std::string authority, std::string instance, std::uint64_t generation, Digest digest)
    : authority_(std::move(authority)), instance_(std::move(instance)), generation_(generation), digest_(digest) {}

std::string AuthorityRef::canonical() const {
    CanonicalWriter writer;
    writer.raw("{");
    writer.raw("\"authority\":");
    writer.quoted(authority_);
    writer.raw(",\"digest\":");
    writer.digest(digest_);
    writer.raw(",\"generation\":");
    writer.unsigned_integer(generation_);
    writer.raw(",\"instance\":");
    writer.quoted(instance_);
    writer.raw("}");
    return writer.take();
}

Digest AuthorityRef::structural_digest() const {
    CanonicalWriter writer;
    append_framed(writer, "recovery.authority_ref.v1");
    append_framed(writer, authority_);
    append_framed(writer, instance_);
    append_framed_u64(writer, generation_);
    append_framed(writer, digest_.hex());
    return writer.digest_of();
}

std::optional<AuthorityRef> AuthorityRef::from_canonical(std::string_view text) {
    // Read by the same strict decoder every record goes through, so that a name
    // may carry whatever canonical() can write. What the reference renders to has
    // to be the text itself: no other spelling is canonical.
    json::Decoder decoder(text);
    const auto value = decoder.decode();
    if (!value.has_value() || value.value().kind() != json::Value::Kind::Object) {
        return std::nullopt;
    }
    const json::Object& members = value.value().object();
    const auto authority = members.find("authority");
    const auto digestText = members.find("digest");
    const auto generation = members.find("generation");
    const auto instance = members.find("instance");
    if (authority == members.end() || digestText == members.end() || generation == members.end() ||
        instance == members.end()) {
        return std::nullopt;
    }
    const auto digest = Digest::parse(digestText->second.string());
    if (!digest.has_value()) {
        return std::nullopt;
    }
    AuthorityRef reference{authority->second.string(), instance->second.string(), generation->second.unsigned_value(),
                           *digest};
    if (reference.canonical() != text) {
        return std::nullopt;
    }
    return reference;
}

bool operator<(const AuthorityRef& lhs, const AuthorityRef& rhs) noexcept {
    if (lhs.authority_ != rhs.authority_) {
        return lhs.authority_ < rhs.authority_;
    }
    if (lhs.instance_ != rhs.instance_) {
        return lhs.instance_ < rhs.instance_;
    }
    if (lhs.generation_ != rhs.generation_) {
        return lhs.generation_ < rhs.generation_;
    }
    return lhs.digest_ < rhs.digest_;
}

std::string_view to_string(Domain value) {
    switch (value) {
        case Domain::Power:
            return "power";
        case Domain::Cooling:
            return "cooling";
        case Domain::Capacity:
            return "capacity";
        case Domain::Workload:
            return "workload";
        case Domain::Network:
            return "network";
        case Domain::FacilityPolicy:
            return "facility_policy";
        case Domain::Safety:
            return "safety";
    }
    return "unknown";
}

std::optional<Domain> domain_from_string(std::string_view text) {
    if (text == "power") {
        return Domain::Power;
    }
    if (text == "cooling") {
        return Domain::Cooling;
    }
    if (text == "capacity") {
        return Domain::Capacity;
    }
    if (text == "workload") {
        return Domain::Workload;
    }
    if (text == "network") {
        return Domain::Network;
    }
    if (text == "facility_policy") {
        return Domain::FacilityPolicy;
    }
    if (text == "safety") {
        return Domain::Safety;
    }
    return std::nullopt;
}

std::string AuthorityId::canonical() const {
    CanonicalWriter writer;
    append_framed(writer, "recovery.authority_id.v1");
    append_framed(writer, to_string(domain_));
    append_framed(writer, instance_);
    return writer.take();
}

}  // namespace recovery
