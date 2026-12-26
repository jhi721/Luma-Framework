// Depth, normals and occlusion of a big FBX model on the CPU, for Check.py: MeshTrace <model> <folder with its textures' alpha, <name>.alpha: width
// and height as uint32, then 8 bits each> <job> . The job, a line each: "camera <origin> <right> <up> <forward> <UV to view: scale, offset> <width>
// <height> <rays per pixel, 0: no occlusion> <radius> <falloff> <output>": float32 depth, 3 normals in view space, and the occlusion with rays.
// Without a job it prints the model's bounds and cameras. In meters, y up. Triangles whose texture's alpha is below one half aren't there.
#include "ufbx.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <numeric>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
struct Float3
{
   float x = 0, y = 0, z = 0;

   float operator[](int i) const { return i == 0 ? x : i == 1 ? y
                                                              : z; }
};

Float3 operator+(Float3 a, Float3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

Float3 operator-(Float3 a, Float3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }

Float3 operator*(Float3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

float Dot(Float3 a, Float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

Float3 Cross(Float3 a, Float3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Float3 Normalize(Float3 a) { return a * (1.f / std::sqrt(std::max(Dot(a, a), 1e-30f))); }

Float3 Min(Float3 a, Float3 b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }

Float3 Max(Float3 a, Float3 b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

struct Alpha
{
   uint32_t width = 0, height = 0;
   std::vector<uint8_t> texels;
};

struct Triangle
{
   Float3 a, ab, ac;
   std::array<Float3, 3> normals;
   std::array<std::array<float, 2>, 3> uvs;
   int alpha = -1;
};

struct Node
{
   Float3 low, high;
   uint32_t first = 0; // Child, or triangle
   uint32_t count = 0; // 0: children at first and first + 1
};

std::vector<Triangle> triangles;
std::vector<Alpha> alphas;
std::vector<Node> nodes;

template <typename Function>
void Parallel(size_t count, size_t step, Function function)
{
   std::atomic<size_t> next = 0;
   std::vector<std::jthread> threads;
   for (unsigned i = 0; i < std::max(std::thread::hardware_concurrency() - 2, 1u); i++)
      threads.emplace_back([&] {
         for (size_t begin; (begin = next.fetch_add(step)) < count;)
            function(begin, std::min(begin + step, count));
      });
}

void Load(const char* path, const std::string& textures)
{
   ufbx_load_opts options = {};
   options.target_axes = ufbx_axes_right_handed_y_up;
   options.target_unit_meters = 1.0f;
   options.generate_missing_normals = true;
   ufbx_error error;
   ufbx_scene* scene = ufbx_load_file(path, &options, &error);
   if (!scene)
   {
      printf("%s: %s\n", path, error.description.data);
      exit(1);
   }
   std::map<std::string, int> found;
   for (const ufbx_node* node : scene->nodes)
   {
      if (node->camera)
      {
         const ufbx_matrix& m = node->node_to_world;
         printf("camera %s: at %.2f %.2f %.2f, x axis %.2f %.2f %.2f, fov %.1f\n", node->name.data, m.cols[3].x, m.cols[3].y, m.cols[3].z, m.cols[0].x, m.cols[0].y, m.cols[0].z, node->camera->field_of_view_deg.y);
      }
      const ufbx_mesh* mesh = node->mesh;
      if (!mesh || !node->visible)
         continue;
      const ufbx_matrix to_normal = ufbx_matrix_for_normals(&node->geometry_to_world);
      std::vector<uint32_t> indices(mesh->max_face_triangles * 3);
      for (size_t face = 0; face < mesh->num_faces; face++)
      {
         int alpha = -1;
         if (mesh->face_material.count)
         {
            const ufbx_material* material = node->materials.count ? node->materials[mesh->face_material[face]] : mesh->materials[mesh->face_material[face]];
            const ufbx_texture* texture = material ? material->fbx.diffuse_color.texture : nullptr;
            if (texture)
            {
               std::string name = texture->relative_filename.data;
               name = name.substr(name.find_last_of("/\\") + 1);
               name = name.substr(0, name.find_last_of('.'));
               const auto [entry, is_new] = found.try_emplace(name, -1);
               std::ifstream file;
               if (is_new && (file.open(textures + "/" + name + ".alpha", std::ios::binary), file))
               {
                  Alpha image;
                  file.read(reinterpret_cast<char*>(&image.width), 4).read(reinterpret_cast<char*>(&image.height), 4);
                  image.texels.resize(size_t(image.width) * image.height);
                  file.read(reinterpret_cast<char*>(image.texels.data()), std::streamsize(image.texels.size()));
                  entry->second = int(alphas.size());
                  alphas.push_back(std::move(image));
               }
               alpha = entry->second;
            }
         }
         const uint32_t count = ufbx_triangulate_face(indices.data(), indices.size(), mesh, mesh->faces[face]);
         for (uint32_t i = 0; i < count; i++)
         {
            Triangle triangle = {.alpha = alpha};
            std::array<Float3, 3> points;
            for (int corner = 0; corner < 3; corner++)
            {
               const uint32_t index = indices[i * 3 + corner];
               const ufbx_vec3 point = ufbx_transform_position(&node->geometry_to_world, ufbx_get_vertex_vec3(&mesh->vertex_position, index));
               const ufbx_vec3 normal = ufbx_transform_direction(&to_normal, ufbx_get_vertex_vec3(&mesh->vertex_normal, index));
               points[corner] = {float(point.x), float(point.y), float(point.z)};
               triangle.normals[corner] = Normalize({float(normal.x), float(normal.y), float(normal.z)});
               if (mesh->vertex_uv.exists)
               {
                  const ufbx_vec2 uv = ufbx_get_vertex_vec2(&mesh->vertex_uv, index);
                  triangle.uvs[corner] = {float(uv.x), float(uv.y)};
               }
            }
            triangle.a = points[0];
            triangle.ab = points[1] - points[0];
            triangle.ac = points[2] - points[0];
            triangles.push_back(triangle);
         }
      }
   }
   ufbx_free_scene(scene);
}

// Of the boxes' centers in 16 bins, by the surface area
void Build()
{
   struct Box
   {
      Float3 low, high;
   };

   std::vector<Box> boxes(triangles.size());
   for (size_t i = 0; i < triangles.size(); i++)
   {
      const Triangle& t = triangles[i];
      const Float3 b = t.a + t.ab, c = t.a + t.ac;
      boxes[i] = {Min(t.a, Min(b, c)), Max(t.a, Max(b, c))};
   }
   std::vector<uint32_t> order(triangles.size());
   std::iota(order.begin(), order.end(), 0u);
   nodes.reserve(triangles.size() * 2);
   nodes.push_back({.first = 0, .count = uint32_t(triangles.size())});
   constexpr float FAR_AWAY = 1e30f;
   const auto area = [](const Box& box) {
      const Float3 d = box.high - box.low;
      return d.x < 0.f ? 0.f : d.x * d.y + d.y * d.z + d.z * d.x;
   };
   for (size_t current = 0; current < nodes.size(); current++)
   {
      const uint32_t first = nodes[current].first, count = nodes[current].count;
      const Box nothing = {{FAR_AWAY, FAR_AWAY, FAR_AWAY}, {-FAR_AWAY, -FAR_AWAY, -FAR_AWAY}};
      Box bounds = nothing, centers = nothing;
      for (uint32_t i = first; i < first + count; i++)
      {
         const Box& box = boxes[order[i]];
         const Float3 center = (box.low + box.high) * 0.5f;
         bounds = {Min(bounds.low, box.low), Max(bounds.high, box.high)};
         centers = {Min(centers.low, center), Max(centers.high, center)};
      }
      nodes[current].low = bounds.low;
      nodes[current].high = bounds.high;
      if (count <= 3)
         continue;
      constexpr int BINS = 16;
      float best = FAR_AWAY;
      int best_axis = -1, best_bin = 0;
      for (int axis = 0; axis < 3; axis++)
      {
         const float extent = centers.high[axis] - centers.low[axis];
         if (extent <= 0.f)
            continue;
         std::array<Box, BINS> bins;
         bins.fill(nothing);
         std::array<uint32_t, BINS> counts = {};
         for (uint32_t i = first; i < first + count; i++)
         {
            const Box& box = boxes[order[i]];
            const int bin = std::min(int(((box.low[axis] + box.high[axis]) * 0.5f - centers.low[axis]) / extent * BINS), BINS - 1);
            bins[bin] = {Min(bins[bin].low, box.low), Max(bins[bin].high, box.high)};
            counts[bin]++;
         }
         std::array<float, BINS> right = {};
         Box sum = nothing;
         uint32_t total = 0;
         for (int bin = BINS - 1; bin > 0; bin--)
         {
            sum = {Min(sum.low, bins[bin].low), Max(sum.high, bins[bin].high)};
            total += counts[bin];
            right[bin] = area(sum) * float(total);
         }
         sum = nothing;
         total = 0;
         for (int bin = 0; bin < BINS - 1; bin++)
         {
            sum = {Min(sum.low, bins[bin].low), Max(sum.high, bins[bin].high)};
            total += counts[bin];
            const float cost = area(sum) * float(total) + right[bin + 1];
            if (total != 0 && total != count && cost < best)
            {
               best = cost;
               best_axis = axis;
               best_bin = bin;
            }
         }
      }
      if (best_axis < 0 || (best >= area(bounds) * float(count) && count <= 8))
         continue;
      const float extent = centers.high[best_axis] - centers.low[best_axis];
      const auto middle = std::partition(order.begin() + first, order.begin() + first + count, [&](uint32_t i) {
         return std::min(int(((boxes[i].low[best_axis] + boxes[i].high[best_axis]) * 0.5f - centers.low[best_axis]) / extent * BINS), BINS - 1) <= best_bin;
      });
      const uint32_t left = uint32_t(middle - order.begin()) - first;
      const uint32_t child = uint32_t(nodes.size());
      nodes.push_back({.first = first, .count = left});
      nodes.push_back({.first = first + left, .count = count - left});
      nodes[current].first = child;
      nodes[current].count = 0;
   }
   std::vector<Triangle> sorted(triangles.size());
   for (size_t i = 0; i < order.size(); i++)
      sorted[i] = triangles[order[i]];
   triangles = std::move(sorted);
}

struct Hit
{
   float distance;
   int triangle = -1;
   float u = 0, v = 0;
};

bool IsThere(const Triangle& triangle, float u, float v)
{
   if (triangle.alpha < 0)
      return true;
   const Alpha& alpha = alphas[triangle.alpha];
   const auto wrap = [](float x, uint32_t size) { return std::min(uint32_t((x - std::floor(x)) * float(size)), size - 1); };
   const auto uv = [&](int i) { return triangle.uvs[0][i] * (1 - u - v) + triangle.uvs[1][i] * u + triangle.uvs[2][i] * v; };
   return alpha.texels[size_t(wrap(1.f - uv(1), alpha.height)) * alpha.width + wrap(uv(0), alpha.width)] >= 128;
}

Hit Trace(Float3 origin, Float3 ray, float limit)
{
   Hit hit = {limit};
   const Float3 inverse = {1.f / (ray.x == 0.f ? 1e-20f : ray.x), 1.f / (ray.y == 0.f ? 1e-20f : ray.y), 1.f / (ray.z == 0.f ? 1e-20f : ray.z)};
   const auto enter = [&](const Node& node) {
      const Float3 a = node.low - origin, b = node.high - origin;
      const float x0 = a.x * inverse.x, x1 = b.x * inverse.x, y0 = a.y * inverse.y, y1 = b.y * inverse.y, z0 = a.z * inverse.z, z1 = b.z * inverse.z;
      const float near_side = std::max({std::min(x0, x1), std::min(y0, y1), std::min(z0, z1), 0.f}), far_side = std::min({std::max(x0, x1), std::max(y0, y1), std::max(z0, z1), hit.distance});
      return near_side <= far_side ? near_side : 1e30f;
   };
   std::array<uint32_t, 128> stack;
   int depth = 0;
   uint32_t current = 0;
   for (;;)
   {
      const Node& node = nodes[current];
      if (node.count != 0)
      {
         for (uint32_t i = node.first; i < node.first + node.count; i++)
         {
            const Triangle& t = triangles[i];
            const Float3 p = Cross(ray, t.ac);
            const float determinant = Dot(t.ab, p);
            if (std::abs(determinant) < 1e-14f)
               continue;
            const Float3 offset = origin - t.a;
            const float u = Dot(offset, p) / determinant;
            if (u < 0.f || u > 1.f)
               continue;
            const Float3 q = Cross(offset, t.ab);
            const float v = Dot(ray, q) / determinant;
            const float distance = Dot(t.ac, q) / determinant;
            if (v >= 0.f && u + v <= 1.f && distance > 1e-4f && distance < hit.distance && IsThere(t, u, v))
               hit = {distance, int(i), u, v};
         }
      }
      else
      {
         const float left = enter(nodes[node.first]), right = enter(nodes[node.first + 1]);
         const bool is_left_nearer = left <= right;
         if (std::max(left, right) < 1e30f)
            stack[depth++] = node.first + (is_left_nearer ? 1 : 0);
         if (std::min(left, right) < 1e30f)
         {
            current = node.first + (is_left_nearer ? 0 : 1);
            continue;
         }
      }
      if (depth == 0)
         return hit;
      current = stack[--depth];
   }
}

uint32_t Hash(uint32_t v)
{
   v = (v ^ 61u) ^ (v >> 16);
   v *= 9u;
   v ^= v >> 4;
   v *= 0x27d4eb2du;
   return v ^ (v >> 15);
}

void Render(std::istringstream& words)
{
   Float3 origin;
   std::array<Float3, 3> axes;
   std::array<float, 4> to_view;
   uint32_t width = 0, height = 0, rays = 0;
   float radius = 0, falloff = 0;
   std::string output;
   const auto read = [&](Float3& v) { words >> v.x >> v.y >> v.z; };
   read(origin);
   for (Float3& axis : axes)
      read(axis);
   for (float& value : to_view)
      words >> value;
   words >> width >> height >> rays >> radius >> falloff >> output;
   const size_t channels = rays ? 5 : 4;
   std::vector<float> image(size_t(width) * height * channels);
   Parallel(height, 4, [&](size_t begin, size_t end) {
      for (size_t y = begin; y < end; y++)
         for (size_t x = 0; x < width; x++)
         {
            float* texel = &image[(y * width + x) * channels];
            const Float3 ray = axes[0] * ((float(x) + 0.5f) / float(width) * to_view[0] + to_view[2]) + axes[1] * ((float(y) + 0.5f) / float(height) * to_view[1] + to_view[3]) + axes[2];
            const Hit hit = Trace(origin, ray, 1000.f);
            texel[0] = hit.distance;
            texel[3] = -1.f;
            if (rays)
               texel[4] = 1.f;
            if (hit.triangle < 0)
               continue;
            const Triangle& t = triangles[hit.triangle];
            // The side that is seen
            Float3 face = Normalize(Cross(t.ab, t.ac));
            face = Dot(face, ray) > 0.f ? face * -1.f : face;
            Float3 normal = Normalize(t.normals[0] * (1 - hit.u - hit.v) + t.normals[1] * hit.u + t.normals[2] * hit.v);
            normal = Dot(normal, face) < 0.f ? normal * -1.f : normal;
            for (int i = 0; i < 3; i++)
               texel[1 + i] = Dot(normal, axes[i]);
            if (!rays)
               continue;
            const Float3 position = origin + ray * hit.distance + face * (1e-4f * hit.distance + 5e-4f);
            const Float3 tangent = Normalize(Cross(std::abs(normal.y) < 0.9f ? Float3{0, 1, 0} : Float3{1, 0, 0}, normal)), bitangent = Cross(normal, tangent);
            const uint32_t seed = Hash(uint32_t(x) + Hash(uint32_t(y)));
            float sum = 0.f;
            for (uint32_t i = 0; i < rays; i++)
            {
               const double first = double(seed & 0xFFFF) / 65536.0 + i * 0.7548776662466927, second = double(seed >> 16) / 65536.0 + i * 0.5698402909980532;
               const float angle = float(first - std::floor(first)) * 6.2831853f, height_squared = float(second - std::floor(second)), side = std::sqrt(height_squared);
               const Hit blocked = Trace(position, tangent * (std::cos(angle) * side) + bitangent * (std::sin(angle) * side) + normal * std::sqrt(1.f - height_squared), radius);
               sum += blocked.triangle < 0 ? 1.f : std::clamp((blocked.distance - radius * (1.f - falloff)) / (radius * falloff), 0.f, 1.f);
            }
            texel[4] = sum / float(rays);
         }
   });
   std::ofstream(output, std::ios::binary).write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size() * 4));
}
} // namespace

int main(int count, char** arguments)
{
   if (count < 3)
      return 1;
   const auto started = std::chrono::steady_clock::now();
   const auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
   Load(arguments[1], arguments[2]);
   const double loaded = elapsed();
   Build();
   printf("%zu triangles, %zu textures with alpha, %.1f %.1f %.1f to %.1f %.1f %.1f, loaded in %.1f s, sorted in %.1f s\n", triangles.size(), alphas.size(), nodes[0].low.x, nodes[0].low.y, nodes[0].low.z, nodes[0].high.x, nodes[0].high.y, nodes[0].high.z, loaded,
      elapsed() - loaded);
   if (count < 4)
      return 0;
   std::ifstream job(arguments[3]);
   for (std::string line; std::getline(job, line);)
   {
      std::istringstream words(line);
      std::string command;
      words >> command;
      if (command == "camera")
         Render(words);
   }
   printf("all in %.1f s\n", elapsed());
}
