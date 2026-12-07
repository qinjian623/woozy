// Included by runtime/native/panic.cpp: dyn Trait box helpers.
// dyn Trait boxes are one-element Vecs whose payload pointer is the fat
// pointer's data field. These two helpers recover the descriptor without
// exposing LangVec layout to generated code. They are only valid for the
// compiler-created one-element box whose payload is inline.
static inline LangVec *trait_box_owner(void *data) noexcept {
  return reinterpret_cast<LangVec *>(static_cast<unsigned char *>(data) -
                                     kVecHeaderBytes);
}
extern "C" void lang_trait_box_release_v1(void *data) noexcept {
  lang_vec_release_v1(trait_box_owner(data));
}
extern "C" void *lang_trait_box_clone_v1(void *data) noexcept {
  lang_vec_retain_v1(trait_box_owner(data));
  return data;
}
extern "C" void *lang_trait_box_target_v1(void *data) noexcept {
  return trait_box_owner(data);
}
