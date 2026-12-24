#pragma once

// Luma's own shaders by name (see "RegisterShaders()" of each feature). Null while they are still compiling
inline com_ptr<ID3D11PixelShader> FindPixelShader(const DeviceData& device_data, uint32_t name_hash)
{
   const std::shared_lock lock(s_mutex_shader_objects);
   const auto it = device_data.native_pixel_shaders.find(name_hash);
   return it != device_data.native_pixel_shaders.end() ? it->second : com_ptr<ID3D11PixelShader>();
}

inline com_ptr<ID3D11ComputeShader> FindComputeShader(const DeviceData& device_data, uint32_t name_hash)
{
   const std::shared_lock lock(s_mutex_shader_objects);
   const auto it = device_data.native_compute_shaders.find(name_hash);
   return it != device_data.native_compute_shaders.end() ? it->second : com_ptr<ID3D11ComputeShader>();
}

inline com_ptr<ID3D11VertexShader> FindVertexShader(const DeviceData& device_data, uint32_t name_hash)
{
   const std::shared_lock lock(s_mutex_shader_objects);
   const auto it = device_data.native_vertex_shaders.find(name_hash);
   return it != device_data.native_vertex_shaders.end() ? it->second : com_ptr<ID3D11VertexShader>();
}
