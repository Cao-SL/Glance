// Image viewer: raster images decoded with WIC on a worker thread, SVG previews rendered with Direct2D;
// fit / zoom at the cursor / pan, checkerboard behind transparency.
#pragma once
#include "doc.h"
#include "pane.h"

bool IsImagePath(const wstring& path);
bool IsSvgDoc(const Doc* d);  // a text document with an .svg extension
// The natural size of an SVG document (CSS px), from the root element's width / height / viewBox, as a browser sizes it
// as an image: a length missing (or a percentage) follows from the other and the viewBox's aspect ratio, without a
// viewBox it is 300 x 150. ratioOnly: neither length is given, only a viewBox: w x h is that viewBox, and a browser
// would fill the width it has with that aspect ratio. False when the text has no <svg element.
bool SvgNaturalSize(const string& text, float& w, float& h, bool* ratioOnly = nullptr);
// Whether its <use> elements multiply to more than can be drawn: a few KB that use what uses others ten times over, some
// levels deep, keep Direct2D busy without end and take all memory. To be asked before CreateSvgDocument. Any thread.
bool SvgTooComplex(const string& text);
inline const wchar_t* const kSvgTooComplex = L"此 SVG 重复引用的元素过多，无法显示";
struct ID2D1SvgDocument;
struct IWICBitmapDecoder;
struct IWICImagingFactory;
// After CreateSvgDocument: the root <svg> fills the viewport the document is given (its own width / height are in the
// natural size already, and Direct2D may not know their units), and one without a viewBox gets one of its natural
// size, so that it scales with the size it is drawn at, as an image in a browser does.
void SvgFitRoot(ID2D1SvgDocument* doc, float natW, float natH);

class ImageView : public Pane {
 public:
  ImageView();
  ~ImageView();
  void SetDoc(DocPtr d);  // DocKind::Image, or a Preview doc with svgPreview
  Doc* Current() const { return doc_.get(); }
  void Reload();  // re-read the file (Image) or the source text (SVG)
  void ApplyZoomKey(int how);  // 1 in, -1 out, 0 fit, 2 actual size

  struct Info {
    bool loading = false, ok = false, svg = false;
    int w = 0, h = 0, frames = 0;  // natural size (pixels; CSS px for SVG)
    wstring format, error;
    float zoom = 1;  // current scale (1 = 100%)
    bool fit = true;
  };
  Info GetInfo() const;
  struct Spot {  // where the view is, to come back to
    bool fit = true;
    float zoom = 1, panX = 0, panY = 0;
  };
  Spot GetSpot() const { return {fit_, zoom_, panX_, panY_}; }
  void SetSpot(const Spot& p);
  void ZoomMenu();
  std::function<void()> onState;  // info / zoom changed
  std::function<void()> onFocus;

 protected:
  void Paint(Canvas& c) override;
  void Resized() override;
  void Wheel(float n, bool horizontal, unsigned mods) override;
  void MouseMove(float x, float y, unsigned mods) override;
  void MouseDown(float x, float y, int b, unsigned mods, bool dbl) override;
  void MouseUp(float x, float y, int b, unsigned mods) override;
  bool KeyDown(UINT vk, unsigned mods) override;
  HCURSOR CursorAt(float x, float y) override;
  void FocusChanged(bool f) override;

 public:
  struct Pixels {  // decoded pixels
    int w = 0, h = 0;        // decoded bitmap size
    int srcW = 0, srcH = 0;  // natural size (after orientation)
    int frames = 1;
    double scale = 1;        // bitmap pixels per image pixel
    wstring format;
    std::vector<uint8_t> data;  // 32bpp premultiplied BGRA
  };
  // Decodes the first frame of an image file with WIC (any thread), EXIF orientation applied; scaled down to fit
  // maxDim pixels on its longer side when maxDim > 0 (and always within texture and memory limits).
  static std::shared_ptr<Pixels> DecodeFile(const wstring& path, wstring& err, int maxDim = 0);
  struct DecodeOpts {
    int maxDim = 0;
    double maxPixels = 64e6;
    double scale = 1;       // at most this many bitmap pixels per image pixel (two versions compared: the same for both)
    bool sizeOnly = false;  // the size, the format and the scale it would be decoded at, without the pixels
  };
  // The same for the bytes of a file (a version out of git)
  static std::shared_ptr<Pixels> DecodeBytes(const string& bytes, wstring& err, const DecodeOpts& o);

 private:
  static std::shared_ptr<Pixels> Decode(IWICImagingFactory* wic, IWICBitmapDecoder* dec, wstring& err, const DecodeOpts& o);
  DocPtr doc_;
  std::shared_ptr<Pixels> px_;     // decoded raster image
  std::shared_ptr<bool> alive_;    // guards worker callbacks
  bool loading_ = false;
  wstring error_;
  // SVG
  string svgText_;
  float svgW_ = 0, svgH_ = 0;
  bool svg_ = false;
  // per render target resources
  ID2D1RenderTarget* rtKey_ = nullptr;
  ComPtr<ID2D1RenderTarget> rtRef_;
  ComPtr<ID2D1Bitmap> bmp_;
  ComPtr<ID2D1BitmapBrush> checker_;
  bool checkerDark_ = false;
  ComPtr<IUnknown> svgDoc_;  // ID2D1SvgDocument
  bool svgFailed_ = false;
  string svgGoodText_;  // last source that rendered, shown while the current one has errors
  float svgGoodW_ = 0, svgGoodH_ = 0;
  ComPtr<IUnknown> svgGoodDoc_;
  // view
  bool fit_ = true;
  float zoom_ = 1, panX_ = 0, panY_ = 0;
  bool dragging_ = false;
  float dragX_ = 0, dragY_ = 0, dragPanX_ = 0, dragPanY_ = 0;

  void Load();
  void LoadSvg();
  void ResetResources();
  bool NaturalSize(float& w, float& h) const;  // in DIPs
  float Scale() const;
  void ImageRect(float& x, float& y, float& w, float& h) const;
  void ClampPan();
  void ZoomAt(float factor, float cx, float cy);
  void SetZoom(float z, float cx, float cy);
  void Changed();
};
