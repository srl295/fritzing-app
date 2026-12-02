/*******************************************************************

Part of the Fritzing project - http://fritzing.org
Copyright (c) 2007-2019 Fritzing

Fritzing is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, orF
(at your option) any later version.

Fritzing is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Fritzing.  If not, see <http://www.gnu.org/licenses/>.

********************************************************************/

#include "groundplanegenerator.h"
#include "../utils/graphicsutils.h"
#include "../utils/textutils.h"
#include "../processeventblocker.h"
#include "clipperhelpers.h"

#include <clipper2/clipper.h>

#include <QBitArray>
#include <QFile>
#include <QPainter>
#include <QPaintDevice>
#include <QPaintEngine>
#include <QSvgRenderer>
#include <QDate>
#include <QTextStream>
#include <QtGlobal>
#include <qmath.h>

#include <boost/math/special_functions/relative_difference.hpp>
using boost::math::epsilon_difference;

#include <limits>
#include <QtConcurrentRun>

using namespace Clipper2Lib;


const QString GroundPlaneGenerator::KeepoutSettingName("GPG_Keepout");
const double GroundPlaneGenerator::KeepoutDefaultMils = 10;

static QList<Paths64> convertCopperPolygonsToGroundPlane(Paths64 nonCopper, Paths64 thermalReliefPads, double pixelFactor, double keepoutMils, QPointF *seedPoint);

class GroundPlanePaintDevice;

class GroundPlanePaintEngine : public QPaintEngine {

public:
	GroundPlanePaintEngine() : QPaintEngine((QPaintEngine::PaintEngineFeatures) (QPaintEngine::AllFeatures
			& ~QPaintEngine::PatternBrush
			//& ~QPaintEngine::PainterPaths
			& ~QPaintEngine::PerspectiveTransform
			& ~QPaintEngine::ConicalGradientFill
			& ~QPaintEngine::PorterDuff)), clipperPaths() {
	}

	virtual bool begin(QPaintDevice */*pdev*/) override {
		return true;
	}

	virtual bool end() override {
		return true;
	}

	virtual void updateState(const QPaintEngineState &/*state*/) override {

	}

	virtual void drawPixmap(const QRectF &/*r*/, const QPixmap &/*pm*/, const QRectF &/*sr*/) override {

	}

	virtual void drawPath(const QPainterPath &path) override;

	virtual void drawPolygon(const QPointF *points, int pointCount, PolygonDrawMode mode) override;

	virtual QPaintEngine::Type type() const override {
		return User;
	}

	Paths64 grabCopper() {
		return Union(clipperPaths, FillRule::NonZero);
	}

private:
	Paths64 clipperPaths;
};

class GroundPlanePaintDevice : public QPaintDevice {
public:
	GroundPlanePaintDevice(double physicalWidth_, double physicalHeight_, double dpi_)
			: QPaintDevice(), physicalWidth(physicalWidth_), physicalHeight(physicalHeight_), dpi(dpi_),
			  groundPlaneEngine(new GroundPlanePaintEngine()) {
	}

	~GroundPlanePaintDevice() {
		delete groundPlaneEngine;
	}

	virtual QPaintEngine *paintEngine() const {
		return groundPlaneEngine;
	}

	Paths64 grabCopper() const {
		return groundPlaneEngine->grabCopper();
	}

	double physicalWidth;
	double physicalHeight;
	double dpi;
protected:
	virtual int metric(QPaintDevice::PaintDeviceMetric metric) const {
		switch (metric) {
			case PdmWidth:
				return (int) (dpi * physicalWidth);
			case PdmHeight:
				return (int) (dpi * physicalHeight);
			case PdmDepth:
				return 1;
			case PdmNumColors:
				return 2;
			case PdmDpiX:
				return (int) dpi;
			case PdmDpiY:
				return (int) dpi;
			case PdmDevicePixelRatio:
				return 1;
			case PdmDevicePixelRatioScaled:
				return 1;
			case PdmDevicePixelRatioF_EncodedA:
			case PdmDevicePixelRatioF_EncodedB:
				return QPaintDevice::encodeMetricF(metric, 1.0);
			default:
				qWarning("GroundPlanePaintDevice::metric() - metric %d unknown", metric);
				return 0;
		}
	}

private:
	GroundPlanePaintEngine *groundPlaneEngine;
};

QString GroundPlaneGenerator::ConnectorName = "connector0pad";
void saveClipperPathsToFile(Paths64 &paths, double clipperDPI, QString filename);

void GroundPlanePaintEngine::drawPath(const QPainterPath &path) {
	bool hasPen = state->pen().style() != Qt::NoPen;
	bool hasBrush = state->brush().style() != Qt::NoBrush;
	QList<QPolygonF> polygons = path.toSubpathPolygons();
	if (hasBrush) {
		Paths64 paths = polygonsToClipper(polygons, state->transform());
		clipperPaths = Union(clipperPaths, paths, FillRule::NonZero);
	}
	if (hasPen && state->pen().widthF() != 0) {
		QPainterPath stroke = QPainterPathStroker(state->pen()).createStroke(path);
		Paths64 strokePath = polygonsToClipper(stroke.toFillPolygons(), state->transform());
		FillRule fillRule = stroke.fillRule() == Qt::OddEvenFill ? FillRule::EvenOdd : FillRule::NonZero;
		Clipper64 cp;
		cp.AddSubject(clipperPaths);
		cp.AddClip(strokePath);
		cp.Execute(ClipType::Union, fillRule, clipperPaths);
	}
}

void GroundPlanePaintEngine::drawPolygon(const QPointF *points, int pointCount, QPaintEngine::PolygonDrawMode mode) {
	bool hasPen = state->pen().style() != Qt::NoPen;
	bool hasBrush = state->brush().style() != Qt::NoBrush;
	Path64 path;
	Paths64 result;
	for (int i = 0; i < pointCount; i++) {
		const QPointF p2 = state->transform().map(points[i]);
		path << Point64((int64_t) (p2.x()), (int64_t) (p2.y()));
	}
	ClipperOffset co;
	co.AddPath(path, qtToClipperJoinType(state->pen().joinStyle()), qtToClipperEndType(state->pen().capStyle(), mode == QPaintEngine::PolylineMode, hasBrush));
	double delta = hasPen ? state->pen().widthF() / 2 / GraphicsUtils::StandardFritzingDPI * dynamic_cast<GroundPlanePaintDevice *>(paintDevice())->dpi : 0;
	co.Execute(delta, result);
	Clipper64 cp;
	cp.AddSubject(clipperPaths);
	cp.AddClip(result);
	cp.Execute(ClipType::Union, qtToClipperFillType(mode), clipperPaths);
}

GroundPlaneGenerator::GroundPlaneGenerator() {
	m_strokeWidthIncrement = 0;
	m_minRiseSize = m_minRunSize = 1;
}

GroundPlaneGenerator::~GroundPlaneGenerator() {
}

bool GroundPlaneGenerator::generateGroundPlaneUnit(const QString &boardSvg, QSizeF boardImageSize, const QString &svg, QSizeF copperImageSize,
		QStringList &exceptions, QGraphicsItem *board, double res, const QString &color, QPointF whereToStart, double keepoutMils) {

	QRectF bsbr = board->sceneBoundingRect();
	QPointF *s = new QPointF(res * (whereToStart.x() - bsbr.topLeft().x()) / GraphicsUtils::SVGDPI,
			res * (whereToStart.y() - bsbr.topLeft().y()) / GraphicsUtils::SVGDPI);

	GPGParams params;
	params.boardSvg = boardSvg;
	params.boardImageSize = boardImageSize;
	params.svg = svg;
	params.copperImageSize = copperImageSize;
	params.exceptions = exceptions;
	params.board = board;
	params.res = res;
	params.color = color;
	params.keepoutMils = keepoutMils;
	params.seedPoint = s;
	bool result = generateGroundPlaneFn(params);
	delete s;
	return result;
}

bool GroundPlaneGenerator::generateGroundPlane(const QString &boardSvg, QSizeF boardImageSize, const QString &svg, QSizeF copperImageSize,
		QStringList &exceptions, QGraphicsItem *board, double res, const QString &color, double keepoutMils, QList<GroundFillSeed> seeds) {

	GPGParams params;
	params.boardSvg = boardSvg;
	params.keepoutMils = keepoutMils;
	params.boardImageSize = boardImageSize;
	params.svg = svg;
	params.copperImageSize = copperImageSize;
	params.exceptions = exceptions;
	params.board = board;
	params.res = res;
	params.color = color;
	params.seeds = seeds;
	params.seedPoint = NULL;
	QFuture<bool> future = QtConcurrent::run(&GroundPlaneGenerator::generateGroundPlaneFn, this, params);
	while (!future.isFinished()) {
		ProcessEventBlocker::processEvents(200);
	}
	return future.result();
}

void saveClipperPathsToFile(Paths64 &paths, double clipperDPI, QString filename) {
	QFile f(filename);
	f.open(QFile::WriteOnly);
	QTextStream fs(&f);
	fs << clipperPathsToSVG(paths, clipperDPI);
	f.close();
}

bool GroundPlaneGenerator::generateGroundPlaneFn(const GPGParams & constParams) {
	GPGParams params = constParams;
	double bWidth, bHeight;
	double clipperDPI = params.res;
	Paths64 groundConnectorsZone;
	Paths64 groundThermalConnectors;
	createGroundThermalPads(params, clipperDPI, groundConnectorsZone, groundThermalConnectors);

	QRectF br = params.board->sceneBoundingRect();
	bWidth = br.width() / GraphicsUtils::SVGDPI;
	bHeight = br.height() / GraphicsUtils::SVGDPI;
	QSvgRenderer renderer(params.svg.toUtf8());
	QPainter painter;
	GroundPlanePaintDevice copperDevice(bWidth, bHeight, clipperDPI);
	painter.begin(&copperDevice);
	renderer.render(&painter);
	painter.end();
	Paths64 copper = copperDevice.grabCopper();
	GroundPlanePaintDevice boardDevice(bWidth, bHeight, clipperDPI);
	painter.begin(&boardDevice);
	QSvgRenderer(params.boardSvg.toUtf8()).render(&painter);
	painter.end();
	Paths64 board = boardDevice.grabCopper();

	Clipper64 cp;
	Paths64 copperWithoutGroundConnectors;
	Paths64 groundConnectors;
	cp.AddSubject(copper);
	cp.AddClip(groundConnectorsZone);
	cp.Execute(ClipType::Intersection, FillRule::NonZero, groundConnectors);
	cp.Execute(ClipType::Difference, FillRule::NonZero, copperWithoutGroundConnectors);

	cp.Clear();
	Paths64 nonCopper;
	cp.AddSubject(board);

	double BORDERMILS = 30;
	double extraOutlineClearance = BORDERMILS - params.keepoutMils;
	if (extraOutlineClearance > 0) {
		ClipperOffset co;
		Paths64 copperOutlineClearance;
		co.AddPaths(board, JoinType::Round, EndType::Joined);
		co.Execute(extraOutlineClearance / 1000.0 * clipperDPI, copperOutlineClearance);
		cp.AddClip(copperOutlineClearance);
	}

	cp.AddClip(copperWithoutGroundConnectors);
	cp.Execute(ClipType::Difference, FillRule::NonZero, nonCopper);

	ClipperOffset co;
	Paths64 expandedGroundConnectors;
	co.AddPaths(groundConnectors, JoinType::Round, EndType::Polygon);
	co.Execute(params.keepoutMils / 1000.0 * clipperDPI, expandedGroundConnectors);

	cp.Clear();
	Paths64 thermalReliefPads;
	cp.AddSubject(expandedGroundConnectors);
	cp.AddClip(groundThermalConnectors);
	cp.Execute(ClipType::Difference, FillRule::NonZero, thermalReliefPads);

	QList<Paths64> groundCopper = convertCopperPolygonsToGroundPlane(nonCopper, thermalReliefPads, clipperDPI, params.keepoutMils, params.seedPoint);
	makeCopperFillFromPolygons(groundCopper, params.res, params.color, true, QSizeF(.05, .05), 1 / GraphicsUtils::SVGDPI);
	return true;
}

void GroundPlaneGenerator::createGroundThermalPads(GPGParams &params, double clipperDPI, Paths64 &groundConnectorsZone, Paths64 &groundThermalConnectors) {
	QTransform seedInflater;
	QSizeF clipperSize = params.boardImageSize * clipperDPI / GraphicsUtils::SVGDPI;
	seedInflater.scale(clipperSize.width(), clipperSize.height());
	double keepout = params.keepoutMils / 1000.0 * clipperDPI;
	for (int i = 0; i < params.seeds.size(); i++) {
		GroundFillSeed seed = params.seeds[i];
		QPolygonF scaledRect = seedInflater.map(seed.relativeRect);
		groundConnectorsZone << polygonToClipper(scaledRect, QTransform());
		QRectF bounds = scaledRect.boundingRect();
		QPointF center = bounds.center();
		double cx = center.x();
		double cy = center.y();
		double hw = bounds.width() / 2;
		double hh = bounds.height() / 2;
		double halfTraceWidth = std::max(std::min(hw, hh) / 3, keepout / 2);
		Path64 verticalRectangle;
		verticalRectangle
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy - hh - keepout))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy - hh - keepout))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy + hh + keepout))
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy + hh + keepout));
		Path64 verticalRectangle1;
		verticalRectangle1
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy - hh - keepout))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy - hh - keepout))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy - hh / 2))
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy - hh / 2));
		Path64 verticalRectangle2;
		verticalRectangle2
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy + hh / 2))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy + hh / 2))
				<< Point64((int64_t) (cx + halfTraceWidth), (int64_t) (cy + hh + keepout))
				<< Point64((int64_t) (cx - halfTraceWidth), (int64_t) (cy + hh + keepout));
		Path64 horizontalRectangle1;
		horizontalRectangle1
				<< Point64((int64_t) (cx + hw / 2), (int64_t) (cy - halfTraceWidth))
				<< Point64((int64_t) (cx + hw + keepout), (int64_t) (cy - halfTraceWidth))
				<< Point64((int64_t) (cx + hw + keepout), (int64_t) (cy + halfTraceWidth))
				<< Point64((int64_t) (cx + hw / 2), (int64_t) (cy + halfTraceWidth));
		Path64 horizontalRectangle2;
		horizontalRectangle2
				<< Point64((int64_t) (cx - hw - keepout), (int64_t) (cy - halfTraceWidth))
				<< Point64((int64_t) (cx - hw / 2), (int64_t) (cy - halfTraceWidth))
				<< Point64((int64_t) (cx - hw / 2), (int64_t) (cy + halfTraceWidth))
				<< Point64((int64_t) (cx - hw - keepout), (int64_t) (cy + halfTraceWidth));
		groundThermalConnectors << verticalRectangle1 << verticalRectangle2 << horizontalRectangle1 << horizontalRectangle2;
	}
}

Paths64 findPolygonForPoint(PolyTree64 &tree, Point64 seedPoint) {
	PolyPath64 *foundNode = NULL;
	for (size_t i = 0; i < tree.Count(); i++) {
		PolyPath64 *node = tree.Child(i);
		if (PointInPolygon(seedPoint, node->Polygon()) != PointInPolygonResult::IsOutside)
			foundNode = node;
	}
	Paths64 polygon;
	if (foundNode) {
		polygon.push_back(foundNode->Polygon());
		for (size_t i = 0; i < foundNode->Count(); i++) {
			PolyPath64 *child = foundNode->Child(i);
			polygon.push_back(child->Polygon());
			/* for (size_t j = 0; j < child->Count(); j++)
				 contours.append(child->Child(j));*/
		}
	}
	return polygon;
}

// this sorts a polygon tree to a list<(contour, hole1, hole2, ...)>
void sortPolygons(PolyTree64 &tree, QList<Paths64> &polygons) {
	QList<PolyPath64 *> contours;
	for (size_t i = 0; i < tree.Count(); i++) {
		contours.append(tree.Child(i));
	}
	while (contours.length()) {
		PolyPath64 *node = contours.takeFirst();
		Paths64 polygon;
		polygon.push_back(node->Polygon());
		for (size_t i = 0; i < node->Count(); i++) {
			PolyPath64 *child = node->Child(i);
			polygon.push_back(child->Polygon());
			for (size_t j = 0; j < child->Count(); j++)
				contours.append(child->Child(j));
		}
		polygons.append(polygon);
	}
}

Point64 findTopLeftMostPoint(Paths64 &paths) {
	Point64 pt = paths[0][0];
	int64_t leftDistance = pt.x + pt.y;
	for (size_t j = 0; j < paths.size(); j++) {
		Path64 polygon = paths[0];
		for (size_t i = 0; i < polygon.size(); i++) {
			int64_t dist = polygon[i].x + polygon[i].y;
			if (dist < leftDistance) {
				leftDistance = dist;
				pt = polygon[i];
			}
		}
	}
	return pt;
}

QList<Paths64> convertCopperPolygonsToGroundPlane(Paths64 nonCopper, Paths64 thermalReliefPads, double clipperDPI, double keepoutMils, QPointF *seedPoint) {
	Paths64 eroded, intermediate, nonCopperMinusKeepout;
	PolyTree64 groundFill;
	// Clipper2 has no CleanPolygons; SimplifyPaths with Clipper1's default tolerance is the closest equivalent.
	nonCopper = SimplifyPaths(nonCopper, 1.415, true);
	thermalReliefPads = SimplifyPaths(thermalReliefPads, 1.415, true);

	ClipperOffset co;
	co.AddPaths(nonCopper, JoinType::Round, EndType::Polygon);
	co.Execute(-keepoutMils / 1000 * clipperDPI, nonCopperMinusKeepout);

	double cappedKeepoutMils = std::max(keepoutMils / 4.0, 1.0);

	co.Clear();
	co.AddPaths(nonCopperMinusKeepout, JoinType::Round, EndType::Polygon);
	co.Execute(-cappedKeepoutMils / 1000 * clipperDPI, intermediate);
	co.Clear();
	co.AddPaths(intermediate, JoinType::Round, EndType::Polygon);
	co.Execute(cappedKeepoutMils  / 1000 * clipperDPI, eroded);
	eroded = SimplifyPaths(eroded, 1.415, true);

	Clipper64 clipper;
	clipper.AddSubject(eroded);
	clipper.AddClip(thermalReliefPads);
	clipper.Execute(ClipType::Difference, FillRule::Positive, groundFill);

	QList<Paths64> sortedPolygons;
	if (seedPoint == NULL) {
		sortPolygons(groundFill, sortedPolygons);
	} else {
		sortedPolygons.append(findPolygonForPoint(groundFill, Point64((int64_t) seedPoint->x(), (int64_t) seedPoint->y())));
	}
	return sortedPolygons;
}

void GroundPlaneGenerator::makeCopperFillFromPolygons(QList<Paths64> &sortedPolygons, double res,
		const QString &colorString, bool makeConnectorFlag, QSizeF minAreaInches, double minDimensionInches) {
	static const double standardConnectorWidth = .075;
	double targetDiameter = res * standardConnectorWidth;
	double targetDiameterAnd = targetDiameter * 1.25;
	double targetRadius = targetDiameter / 2;
	for(int k = 0; k < sortedPolygons.size(); k++) {
		Paths64 fragment = sortedPolygons[k];
		int64_t minX = std::numeric_limits<int64_t>::max();
		int64_t minY = std::numeric_limits<int64_t>::max();
		int64_t maxX = std::numeric_limits<int64_t>::min();
		int64_t maxY = std::numeric_limits<int64_t>::min();

		for (size_t i = 0; i < fragment.size(); i++) {
			for (size_t j = 0; j < fragment[i].size(); j++) {
				Point64 pt = fragment[i][j];
				minX = std::min(minX, pt.x);
				minY = std::min(minY, pt.y);
				maxX = std::max(maxX, pt.x);
				maxY = std::max(maxY, pt.y);
			}
		}

		double xSpan = (maxX - minX) / res;
		double ySpan = (maxY - minY) / res;
		if ((xSpan < minAreaInches.width() && ySpan < minAreaInches.height()) || xSpan < minDimensionInches || ySpan < minDimensionInches)
			continue;
		double left = minX / res * GraphicsUtils::SVGDPI;
		double top = minY / res * GraphicsUtils::SVGDPI;

		QStringList pSvg(QString("<svg xmlns='http://www.w3.org/2000/svg' width='%1in' height='%2in' viewBox='0 0 %3 %4' >\n")
				.arg(xSpan)
				.arg(ySpan)
				.arg(maxX - minX)
				.arg(maxY - minY));
		pSvg << QString("<g id='%1'>\n").arg(m_layerName);
		pSvg << QString("<path fill='%1' stroke='none' stroke-width='0' d='").arg(colorString);
		for (size_t i = 0; i < fragment.size(); i++) {
			for (size_t j = 0; j < fragment[i].size(); j++) {
				Point64 pt = fragment[i][j];
				pSvg << QString(j == 0 ? "M" : "L");
				pSvg << QString("%1,%2 ").arg(pt.x - minX).arg(pt.y - minY);
			}
			pSvg << "Z";
		}
		pSvg << "'/>\n";
		if (makeConnectorFlag) {
			ClipperOffset co2(2.0, 10);
			Paths64 openedForConnector;
			co2.AddPaths(fragment, JoinType::Round, EndType::Polygon);
			co2.Execute(-targetDiameterAnd / 2, openedForConnector);
			if (openedForConnector.size()) {
				pSvg << QString("<g id='%1'>").arg(ConnectorName);
				Point64 pt = findTopLeftMostPoint(openedForConnector);
				pSvg << QString("<circle cx='%1' cy='%2' r='%3' fill='%4' stroke='none'/>")
						.arg(pt.x - minX)
						.arg(pt.y - minY)
						.arg(targetRadius)
						.arg(colorString);
				pSvg << QString("</g>\n");
			} // Else case: Previous versions of Fritzing turned the complete
			// fragment into a connector if there was no space for a distinct
			// circular connector. This caused a bug (https://github.com/fritzing/fritzing-app/issues/4254)
			// in case the fragment contained real connectors from other parts.
			// I could not find a use case or documentation for ground fill fragments behaving as connectors,
			// so it was probably save to remove the code.
		}
		pSvg << "</g>\n</svg>\n";
		m_newSVGs.append(pSvg.join(""));
		m_newOffsets.append(QPointF(left, top));
	}
}


const QStringList &GroundPlaneGenerator::newSVGs() {
	return m_newSVGs;
}

const QList<QPointF> &GroundPlaneGenerator::newOffsets() {
	return m_newOffsets;
}

void GroundPlaneGenerator::setStrokeWidthIncrement(double swi) {
	m_strokeWidthIncrement = swi;
}

void GroundPlaneGenerator::setLayerName(const QString & layerName) {
	m_layerName = layerName;
}

const QString & GroundPlaneGenerator::layerName() {
	return m_layerName;
}

void GroundPlaneGenerator::setMinRunSize(int mrus, int mris) {
	m_minRunSize = mrus;
	m_minRiseSize = mris;
}

QString GroundPlaneGenerator::mergeSVGs(const QString & initialSVG, const QString & layerName) {
	QDomDocument doc;
	if (!initialSVG.isEmpty()) {
		TextUtils::mergeSvg(doc, initialSVG, layerName);
	}
	for (const QString &newSvg : m_newSVGs) {
		TextUtils::mergeSvg(doc, newSvg, layerName);
	}
	return TextUtils::mergeSvgFinish(doc);
}
